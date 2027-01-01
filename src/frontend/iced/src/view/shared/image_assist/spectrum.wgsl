/// Describes the uniform inputs for one procedural HSV palette quad. This shader needs no scene
/// reads or intermediate textures.
struct Spectrum {
    /// Logical width, height, display scale and palette height fraction.
    frame: vec4<f32>,
    /// Reference hue in degrees, saturation, value and color enable flag.
    center: vec4<f32>,
    /// Channel distances below the reference for the core, paired with the inversion flag.
    lower: vec4<f32>,
    /// Positive core distances for hue, saturation and value.
    upper: vec4<f32>,
    /// Per-channel distances below the reference where coverage falls to zero beyond the core.
    lower_edge: vec4<f32>,
    /// Positive outer distances delimiting color falloff.
    upper_edge: vec4<f32>,
}
/// Per-widget spectrum parameters bound to the first uniform slot.
@group(0) @binding(0) var<uniform> u: Spectrum;
/// Passes the generated quad position and normalized palette coordinates to the fragment stage.
struct Vertex {
    /// Clip-space corner of the current triangle.
    @builtin(position) position: vec4<f32>,
    /// Normalized horizontal hue and vertical palette coordinates.
    @location(0) uv: vec2<f32>,
}
/// Generate two triangles from six vertex indices with the origin at the upper left.
@vertex fn vertex(@builtin(vertex_index) i: u32) -> Vertex {
    let uv = array<vec2<f32>, 6>(vec2(0.,0.), vec2(1.,0.), vec2(0.,1.), vec2(0.,1.), vec2(1.,0.), vec2(1.,1.))[i];
    return Vertex(vec4(2.*uv.x - 1., 1. - 2.*uv.y, 0., 1.), uv);
}

/// Convert hue degrees and fractional saturation and brightness to RGB.
fn rgb(hsv: vec3<f32>) -> vec3<f32> {
    let wave = abs(fract(vec3(hsv.x / 360.) + vec3(0., 2./3., 1./3.)) * 6. - 3.);
    return mix(vec3(1.), clamp(wave - 1., vec3(0.), vec3(1.)), hsv.y) * hsv.z;
}

/// Evaluate the native color criterion before mask processing, ignoring achromatic hue and
/// assigning the antipode to the positive side.
fn strength(hsv: vec3<f32>) -> f32 {
    var delta = hsv - u.center.xyz;
    if delta.x > 180. { delta.x -= 360.; }
    if delta.x <= -180. { delta.x += 360.; }
    if hsv.y == 0. || u.center.y == 0. { delta.x = 0.; }
    let below = delta < vec3(0.);
    let core = select(u.upper.xyz, u.lower.xyz, below);
    let edge = select(u.upper_edge.xyz, u.lower_edge.xyz, below);
    let distance = abs(delta);
    let slope = (edge - distance) / select(vec3(1.), edge - core, edge > core);
    let axis = select(max(slope, vec3(0.)), vec3(1.), distance <= core);
    let included = min(axis.x, min(axis.y, axis.z));
    return select(included, 1. - included, u.lower.w > 0.);
}

/// Shade the palette and exact sample strip, marking wrapped hue bounds and the reference color.
@fragment fn fragment(v: Vertex) -> @location(0) vec4<f32> {
    let size = u.frame.xy;
    let point = v.uv * size;
    let height = u.frame.w * size.y;
    let lane = point.y >= height;
    let t = 2. * point.y / height;
    let sv = select(min(vec2(t, 2. - t), vec2(1.)), u.center.yz, lane);
    let hsv = vec3(360. * v.uv.x, sv);
    let raw = rgb(hsv);
    let enabled = u.center.w > 0.;
    let weight = select(1., strength(hsv), enabled);
    // Project the support onto the two halves of the palette. The top
    // half has V = 1 and the bottom has S = 1. A muted sample can live
    // wholly outside both halves and still have support on the lower strip.
    let lo = u.center.xyz - select(u.lower_edge.xyz, u.lower.xyz, u.lower.w > 0.);
    let hi = u.center.xyz + select(u.upper_edge.xyz, u.upper.xyz, u.lower.w > 0.);
    let t0 = select(2. - hi.z, lo.y, hi.z >= 1.);
    let t1 = select(hi.y, 2. - lo.z, hi.y >= 1.);
    let extent = vec2(u.center.x - max(lo.x, u.center.x - 180.), min(hi.x, u.center.x + 180.) - u.center.x);
    let partial = enabled && u.center.y > 0. && extent.x + extent.y < 360.;
    let mid = u.center.x + (extent.y - extent.x) * 0.5;
    let arc = abs(fract((hsv.x - mid) / 360. + 0.5) - 0.5);
    let dh = select(-size.x, (arc - (extent.x + extent.y) / 720.) * size.x, partial);
    let dy = max(t0 - t, t - t1) * height * 0.5;
    let aa = 0.6 / u.frame.z;
    let muted = raw * 0.49 + vec3(0.065, 0.07, 0.085);
    var color = mix(muted, raw, weight);
    if enabled && !lane && (hi.y >= 1. || hi.z >= 1.) {
        let rim = 1. - smoothstep(0.55 - aa, 0.55 + aa, abs(max(dh, dy)));
        color = mix(color, vec3(1.), rim * 0.85);
    }

    // The lower slice always contains the actual sample, even when it is
    // both desaturated and dark. A light rule also exposes black matches.
    if lane {
        color = mix(raw * 0.25 + vec3(0.04), raw, weight);
        if enabled && point.y > size.y - 2. { color = mix(color, vec3(1.), weight); }
    }
    if abs(point.y - height) <= 0.65 { color = vec3(0.08); }

    // Mark the hue interval at both ends, including intervals crossing red.
    if partial && abs(dh) < 1.6 && (point.y < 8. || lane) {
        color = select(vec3(0.06), vec3(1.), abs(dh) < 0.75);
    }

    // Draw the sample at its tint/shade if represented, or on the lower slice.
    let on_map = u.center.y == 1. || u.center.z == 1.;
    let radius = select(4., 5., on_map);
    let y = select((height + size.y) * 0.5, height * (1. + u.center.y - u.center.z) * 0.5, on_map);
    let inset = vec2(radius + 1.);
    let center = clamp(vec2(size.x * u.center.x / 360., y), inset, max(inset, size - inset));
    let r = distance(center, point);
    let ring = abs(r - radius);
    color = mix(vec3(0.045), color, smoothstep(1.65 - aa, 1.65 + aa, ring));
    color = mix(vec3(1.), color, smoothstep(0.85 - aa, 0.85 + aa, ring));
    return vec4(color, 1.);
}
