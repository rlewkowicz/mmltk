use std::sync::Arc;

use crate::grid::TickWeight;

/// A tick with an assigned screen position.
#[derive(Debug, Clone, PartialEq)]
pub struct PositionedTick {
    /// Screen position (x for vertical ticks, y for horizontal ticks)
    pub screen_pos: f32,
    /// The tick itself.
    pub tick: Tick,
    pub(crate) label: Option<String>,
    pub(crate) extent: f32,
}

impl PositionedTick {
    pub(crate) fn new(screen_pos: f32, tick: Tick) -> Self {
        Self { screen_pos, tick, label: None, extent: 0.0 }
    }
}

/// Budget the numeric glyphs before building Iced elements. Decimal points
/// and signs have smaller advances than digits in the presentation font.
pub(crate) fn label_width(label: &str, size: f32) -> f32 {
    let em: f32 = label.chars().map(|ch| match ch {
        '.' => 0.36,
        '-' => 0.50,
        _ => 0.68,
    }).sum();
    (em * size).ceil() + 1.0
}

/// Label a measured endpoint to four significant figures without trailing zeros.
pub fn compact_reading(value: f64) -> String {
    compact_number(value, (value.abs().log10().floor() as i32).saturating_sub(3))
}

fn compact_number(value: f64, decimal: i32) -> String {
    if value == 0.0 { return "0".into(); }
    let power = value.abs().log10().floor() as i32;
    let scientific = !(-3..5).contains(&power);
    let places = (if scientific { power - decimal } else { -decimal }).clamp(0, 15) as usize;
    let mut text = if scientific { format!("{value:.places$e}") } else { format!("{value:.places$}") };
    if places > 0 {
        let end = text.find('e').unwrap_or(text.len());
        let keep = text[..end].trim_end_matches('0').trim_end_matches('.').len();
        text.replace_range(keep..end, "");
    }
    text
}

/// Space candidates in camera coordinates, then round and label in data
/// coordinates. A bounded index loop also handles extreme zoom where adding
/// a step to a large origin could stall. The grid consumes this same list.
pub(crate) fn compact(
    range: [f64; 2], scale: crate::AxisScale, pixels: f32, size: f32,
    horizontal: bool, integers: bool,
) -> Vec<PositionedTick> {
    let [lo, hi] = range;
    let span = hi - lo;
    if !span.is_finite() || span <= 0.0 || pixels < size { return Vec::new(); }
    let target: usize = if !horizontal { 5 } else if pixels < 260.0 { 3 } else if pixels < 500.0 { 5 } else { 9 };
    let row = (size * 1.3).ceil();
    let limit = if horizontal { target } else { target.min(((pixels + 2.0) / (row + 2.0)) as usize) };
    let mut out = Vec::with_capacity(target);
    if limit == 0 { return out; }
    let step = span / (limit.saturating_sub(1).max(1) as f64);
    let mut ends = [f32::NEG_INFINITY; 10];
    for i in 0..limit {
        let fraction = if limit == 1 { 0.5 } else { i as f64 / (limit - 1) as f64 };
        // Keep the outer grid strokes inside the clipped data rectangle.
        let raw = lo + span * (0.025 + 0.95 * fraction);
        let Some(value) = scale.plot_to_data(raw) else { continue };
        let interval = match scale {
            crate::AxisScale::Linear => step,
            crate::AxisScale::Log { base } => value * (1.0 - base.powf(-step)),
        };
        let decimal = if integers || (horizontal && interval >= 2.0) { 0 }
            else { (interval.log10().floor() as i32).saturating_sub(1).clamp(-308, 308) };
        let unit = 10f64.powi(decimal);
        let mut value = (value / unit).round() * unit;
        if scale == crate::AxisScale::Linear {
            let first = (lo / unit).ceil() * unit;
            let last = (hi / unit).floor() * unit;
            if first > last { continue; }
            value = value.clamp(first, last);
        }
        let Some(plot) = scale.data_to_plot(value) else { continue };
        if !(lo..=hi).contains(&plot) { continue; }
        let along = ((plot - lo) / span) as f32 * pixels;
        let label = compact_number(value, decimal);
        let extent = label_width(&label, size);
        let length = if horizontal { extent } else { row };
        if length > pixels { continue; }
        let start = (along - 0.5 * length).clamp(0.0, pixels - length);
        while i + 1 == limit && out.len() > 1 && start < ends[out.len()] + 3.0 {
            out.pop();
        }
        if start < ends[out.len()] + 3.0 { continue; }
        ends[out.len() + 1] = start + length;
        out.push(PositionedTick {
            screen_pos: if horizontal { along } else { pixels - along },
            tick: Tick::new(value, interval, TickWeight::Major),
            label: Some(label),
            extent,
        });
    }
    out
}

/// A position along an axis where a grid line and tick label is placed.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Tick {
    /// The value at this tick in world coordinates
    pub value: f64,

    /// The step size between ticks
    pub step_size: f64,

    /// The visual weight of the grid line at this tick
    pub line_type: TickWeight,
}

impl Tick {
    /// Create a new tick.
    pub fn new(value: f64, step_size: f64, line_type: TickWeight) -> Self {
        Self {
            value,
            step_size,
            line_type,
        }
    }
}

/// A function which formats tick values into strings for display on the axis.
pub type TickFormatter = Arc<dyn Fn(Tick) -> String + Send + Sync>;

/// A function which generates tick positions along an axis.
///
/// Maps the tuple (min, max, width_pixels) to a vector of ticks.
///
/// ## Arguments
/// - `min`: The minimum value of the axis in world coordinates.
/// - `max`: The maximum value of the axis in world coordinates.
/// - `width_pixels`: The width of the plot along this axis in pixels.
///
/// ## Returns
/// A vector of `Tick` structs representing the positions and weights of ticks along the axis.
pub type TickProducer = Arc<dyn Fn(f64, f64, f64) -> Vec<Tick> + Send + Sync>;

/// A default formatter that displays values with reasonable precision.
pub fn default_formatter(mark: Tick) -> String {
    let log_step = mark.step_size.log10();
    if log_step >= 0.0 {
        format!("{:.0}", mark.value)
    } else {
        let decimal_places = (-log_step).ceil() as usize;
        format!("{:.*}", decimal_places, mark.value)
    }
}

/// A simple formatter for logarithmic ticks with an arbitrary base.
///
/// Expects positive `tick.value` and renders labels as `b^n`, where `b` is the provided base.
pub fn log_formatter(mark: Tick, base: f64) -> String {
    if !mark.value.is_finite() || mark.value <= 0.0 {
        return String::new();
    }
    let exp = mark.value.log(base).round() as i32;

    if base == std::f64::consts::E {
        format!("e^{exp}") // Seems like a ~natural~ special case.
    } else {
        format!("{base}^{:.1}", exp)
    }
}

/// A default tick producer that generates tick positions with appropriate spacing.
pub fn default_tick_producer(min: f64, max: f64, size_pixels: f64) -> Vec<Tick> {
    const GRID_TARGET_LINES: f64 = 20.0;
    // Axis ticks also carry numeric labels; leave room for the text and a gap
    // when several plots share a narrow workspace.
    const GRID_TARGET_SPACING_PX: f64 = 40.0;
    const GRID_MAJOR_INTERVAL: i64 = 10;
    const GRID_MINOR_INTERVAL: i64 = 5;

    // Limit the target number of grid lines based on the size of the viewport
    // and desired spacing in pixels.
    let target_lines = (size_pixels / GRID_TARGET_SPACING_PX)
        .ceil()
        .min(GRID_TARGET_LINES);

    let span = max - min;
    if !span.is_finite() || span <= 0.0 {
        return Vec::new();
    }

    let step = nice_step(span / target_lines);
    let start = (min / step).ceil() * step;

    let mut ticks = Vec::new();
    let mut value = start;

    while value <= max {
        // Calculate the index based on the value's position relative to zero
        // This ensures that the same value always gets the same weight
        let idx = (value / step).round() as i64;

        let weight = if idx % GRID_MAJOR_INTERVAL == 0 {
            TickWeight::Major
        } else if idx % GRID_MINOR_INTERVAL == 0 {
            TickWeight::Minor
        } else {
            TickWeight::SubMinor
        };

        ticks.push(Tick::new(value, step, weight));

        value += step;
    }

    ticks
}

/// A simple powers-only base-10 tick producer.
///
/// Inputs are raw data-space bounds and must be positive.
pub fn log_tick_producer(base: f64, min: f64, max: f64, size_px: f64) -> Vec<Tick> {
    let mut lo = min.min(max);
    let hi = min.max(max);
    if !lo.is_finite() || !hi.is_finite() || hi <= 0.0 {
        return Vec::new();
    }
    lo = lo.max(f64::MIN_POSITIVE);
    if lo > hi {
        return Vec::new();
    }

    let start_exp = lo.log(base).ceil() as i32;
    let end_exp = hi.log(base).floor() as i32;
    if start_exp > end_exp {
        return Vec::new();
    }

    let max_ticks_for_spacing = (size_px / 30.0).ceil() + 1.0;
    let skip = ((end_exp - start_exp + 1) as f64 / max_ticks_for_spacing).ceil() as i32;

    let mut out = Vec::with_capacity((end_exp - start_exp + 1) as usize);
    for (i, exp) in (start_exp..=end_exp).enumerate() {
        if i as i32 % skip != 0 {
            continue;
        }

        let value = base.powi(exp);
        if value.is_finite() {
            out.push(Tick::new(value, base, TickWeight::Major));
        }
    }
    out
}

/// Calculate a "nice" step size for grid lines based on the desired number of divisions.
/// Returns a value that is a multiple of 1, 2, 5, or 10 times a power of 10.
pub fn nice_step(raw: f64) -> f64 {
    const NICE_STEP_BASES: [f64; 4] = [1.0, 2.0, 5.0, 10.0];
    if !raw.is_finite() || raw <= 0.0 {
        return 1.0;
    }
    let exp = raw.log10().floor();
    let base = 10.0_f64.powf(exp);
    for &m in &NICE_STEP_BASES {
        if raw <= m * base {
            return m * base;
        }
    }
    base * 10.0
}
