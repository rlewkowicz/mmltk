//! Analytic rounded-perimeter decoration. One shared pipeline per Iced device;
//! one tiny retained uniform binding per widget, never a per-frame mesh.
use super::super::quad;
use iced::widget::shader;
use iced::{Color, Rectangle};

/// Specifies one animated rounded band drawn from shared shader geometry.
#[derive(Clone, Copy, Debug)]
pub(super) struct Border {
    /// Fractional perimeter phase used to advance the repeating pattern.
    pub phase: f32,
    /// Tint applied to covered fragments of the band.
    pub blue: Color,
    /// Outer corner radius in logical pixels.
    pub radius: f32,
    /// Thickness of the perimeter band in logical pixels.
    pub width: f32,
}

/// Clamp thickness to half the smaller extent and reserve at least half the band for corner radius.
pub(super) fn dimensions(bounds: Rectangle, radius: f32, width: f32) -> (f32, f32) {
    let limit = bounds.width.min(bounds.height).max(0.0) * 0.5;
    let band = width.clamp(0.0, limit);
    // Leave room for the centre of the band even on a square corner.
    (radius.clamp(band * 0.5, limit), band)
}

impl<Message> shader::Program<Message> for Border {
    /// Reuse the enclosing decoration's retained shader state.
    type State = super::State;
    /// Draw the border with three four-component uniform vectors.
    type Primitive = quad::Painted<Self, 3>;
    /// Create the paint primitive, lazily reusing the widget's uniform binding.
    fn draw(&self, state: &Self::State, _: iced::mouse::Cursor, _: Rectangle) -> Self::Primitive {
        quad::Painted {
            paint: *self,
            resources: state.resources.get_or_init(Default::default).clone(),
        }
    }
}

impl quad::Paint<3> for Border {
    /// Identify the progress border in renderer diagnostics.
    const LABEL: &'static str = "progress border";
    /// Supply the perimeter shader to the shared paint pipeline.
    const SOURCE: &'static str = SHADER;
    /// Cover four straight edges and four corners with separate instances.
    const INSTANCES: u32 = 8;
    /// Pack logical dimensions, device scale, animation phase and renderer color into uniforms.
    fn params(&self, bounds: &Rectangle, scale: f32) -> [[f32; 4]; 3] {
        [
            [bounds.width, bounds.height, self.radius, self.width],
            [scale, self.phase, 0.0, 0.0],
            iced::advanced::graphics::color::pack(self.blue).components(),
        ]
    }
}

/// Measure clockwise distance around the band centerline, joining straight edges and quarter
/// circles across the wrap.
const SHADER: &str = r#"
struct Uniforms { size: vec4<f32>, motion: vec4<f32>, blue: vec4<f32> }
@group(0) @binding(0) var<uniform> u: Uniforms;
struct Vertex { @builtin(position) position: vec4<f32>, @location(0) point: vec2<f32> }
@vertex fn vertex(@builtin(vertex_index) index: u32, @builtin(instance_index) instance: u32) -> Vertex {
    let corners = array<vec2<f32>,6>(vec2(0.,0.), vec2(1.,0.), vec2(0.,1.), vec2(0.,1.), vec2(1.,0.), vec2(1.,1.));
    let limit = min(u.size.x, u.size.y) * 0.5;
    let r = min(limit, max(u.size.z, u.size.w + 0.5 / u.motion.x));
    let strip = min(r, max(u.size.w * 2., u.size.w + 0.5 / u.motion.x));
    let w = u.size.x;
    let h = u.size.y;
    // Four tightly sized straight strips plus four corner squares: no core
    // fragment work, mesh construction, or vertex-buffer upload.
    let regions = array<vec4<f32>,8>(
        vec4(r,0.,w-2.*r,strip), vec4(w-strip,r,strip,h-2.*r),
        vec4(r,h-strip,w-2.*r,strip), vec4(0.,r,strip,h-2.*r),
        vec4(0.,0.,r,r), vec4(w-r,0.,r,r),
        vec4(w-r,h-r,r,r), vec4(0.,h-r,r,r));
    let region = regions[instance];
    let point = region.xy + corners[index] * region.zw;
    // Iced already places this primitive in its physical widget viewport.
    // Emit viewport-local NDC while preserving logical fragment coordinates.
    let ndc = point / u.size.xy * 2. - 1.;
    return Vertex(vec4(ndc.x, -ndc.y, 0., 1.), point);
}
@fragment fn fragment(v: Vertex) -> @location(0) vec4<f32> {
    let radius = min(u.size.z, min(u.size.x, u.size.y) * 0.5);
    let half_band = u.size.w * 0.5;
    let r = max(radius - half_band, 0.001);
    let half = u.size.xy * 0.5;
    let q = abs(v.point - half) - (half - vec2(radius));
    let distance = length(max(q, vec2(0.))) + min(max(q.x,q.y),0.) - r;
    let coverage = clamp((half_band - abs(distance)) * u.motion.x + 0.5, 0., 1.);
    if coverage <= 0. { discard; }
    let w = u.size.x - 2. * radius;
    let h = u.size.y - 2. * radius;
    let arc = r * 1.5707963267948966;
    let perimeter = 2. * (w + h) + 4. * arc;
    let p = v.point;
    var distance_along = 0.;
    if p.y < radius && p.x >= radius && p.x <= u.size.x-radius {
        distance_along = p.x-radius;
    } else if p.x > u.size.x-radius && p.y < radius {
        distance_along = w + r * (atan2(p.y-radius, p.x-(u.size.x-radius)) + 1.5707963267948966);
    } else if p.x > u.size.x-radius && p.y <= u.size.y-radius {
        distance_along = w + arc + p.y-radius;
    } else if p.x > u.size.x-radius {
        distance_along = w + arc + h + r * atan2(p.y-(u.size.y-radius), p.x-(u.size.x-radius));
    } else if p.y > u.size.y-radius && p.x >= radius {
        distance_along = w + 2.*arc + h + u.size.x-radius-p.x;
    } else if p.y > u.size.y-radius {
        distance_along = 2.*w + 2.*arc + h + r * (atan2(p.y-(u.size.y-radius), p.x-radius)-1.5707963267948966);
    } else if p.x < radius && p.y >= radius {
        distance_along = 2.*w + 3.*arc + h + u.size.y-radius-p.y;
    } else if p.x < radius {
        distance_along = 2.*(w+h) + 3.*arc + r * (atan2(p.y-radius,p.x-radius)+3.141592653589793);
    } else {
        // A small corner can be narrower than the band. Project the
        // remaining inner pixels onto their nearest straight edge.
        let d = min(p, u.size.xy - p);
        if d.x < d.y {
            distance_along = select(w + arc + p.y - radius,
                2.*w + 3.*arc + h + u.size.y-radius-p.y, p.x < half.x);
        } else {
            distance_along = select(w + 2.*arc + h + u.size.x-radius-p.x,
                p.x-radius, p.y < half.y);
        }
    }
    let interval = perimeter / 10.;
    let within = fract(distance_along / perimeter * 10. - u.motion.y * 10.) * interval;
    let edge = min(within, interval * 0.5 - within);
    let blue = clamp(edge * u.motion.x + 0.5, 0., 1.);
    return vec4(u.blue.rgb, u.blue.a * coverage * blue);
}
"#;
