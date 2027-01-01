//! Browser line boxes and intrinsic widths for Studio text. Use the face
//! selected by the same Iced font system that paints the paragraph.
use iced::advanced::graphics::text::{self as graphics, Paragraph, cosmic_text};
use iced::advanced::text::{self, Paragraph as _};
/// Exposes Iced line metrics to Studio layout and baseline calculations.
pub(super) use iced::advanced::widget::text::LineMetrics as Metrics;
use iced::{Font, Pixels, Size};
use std::cell::{Cell, RefCell};
use std::collections::{HashMap, hash_map::RandomState};
use std::hash::BuildHasher;
use std::rc::Rc;
use std::sync::Arc;

use cosmic_text::harfrust;
use cosmic_text::skrifa::{
    FontRef, MetadataProvider, Tag,
    instance::Size as FontSize,
    raw::{TableProvider, tables::os2::SelectionFlags},
};

/// Uses DejaVu Serif for browser-style serif text.
pub(super) const SERIF: Font = Font::new("DejaVu Serif");
/// Matches packaged form controls to the DejaVu Sans face.
pub(super) const CONTROL: Font = Font::new("DejaVu Sans");
/// Sets the base browser text size in CSS pixels.
pub(super) const DEFAULT_SIZE: f32 = 16.0;
/// Converts the packaged GTK ten-point size at 96 dpi to FreeType pixel precision.
pub(super) const CONTROL_SIZE: f32 = pixel_size(10.0 * 96.0 / 72.0);
/// Counts browser layout units in one CSS pixel.
const UNITS: f32 = 60.0;
/// Gives the smallest representable browser layout step in pixels.
pub(super) const APP_UNIT: f32 = 1.0 / UNITS;

/// Round to the nearest sixty-fourth of a pixel for font sizing.
const fn pixel_size(size: f32) -> f32 {
    (size * 64.0).round() / 64.0
}

/// Round a CSS pixel length to an integral browser layout unit.
pub(super) fn app_px(value: f32) -> f32 {
    (value * UNITS).round() / UNITS
}

/// Construct an unbounded single-line text specification with advanced shaping and optional
/// hinting.
pub(super) fn run(
    font: Font,
    size: f32,
    line_height: text::LineHeight,
    hint_factor: Option<f32>,
) -> text::Text<()> {
    text::Text {
        content: (),
        bounds: Size::INFINITE,
        size: Pixels(size),
        line_height,
        font,
        align_x: text::Alignment::Default,
        align_y: iced::alignment::Vertical::Top,
        shaping: text::Shaping::Advanced,
        wrapping: text::Wrapping::None,
        ellipsis: text::Ellipsis::None,
        hint_factor,
    }
}

/// Shape an unwrapped Iced paragraph to resolve glyphs and fallback faces.
fn paragraph(content: &str, font: Font, size: f32) -> Paragraph {
    Paragraph::with_text(run(font, size, text::LineHeight::default(), None).with_content(content))
}

// Keep only numeric layout data. Input values never pass through this path,
// but option labels and other visible copy can contain user data too.
/// Bounds cached label length in UTF-8 bytes to avoid retaining large shaping buffers.
const LABEL_BYTES: usize = 128;
/// Caps numeric label measurements retained per face.
const LABEL_SLOTS: usize = 512;
/// Limits cached combinations of sizes and line metrics per face.
const METRIC_SLOTS: usize = 64;

/// Retains numeric measurements for a face without storing potentially private label strings.
#[derive(Default)]
struct Measurements {
    /// Caches baseline and line dimensions by font size and line height bits.
    lines: HashMap<(u32, u32), Metrics>,
    /// Caches input character width and padding by size.
    inputs: HashMap<u32, (f32, f32)>,
    /// Holds directly indexed shared glyph measurements for short labels.
    labels: Vec<Option<Rc<Run>>>,
    /// Generates two independent fingerprints for checking slot identity.
    hashes: [RandomState; 2],
}

/// Shares measured width and individual advances without retaining the source text.
struct Run {
    /// Identifies a label and size within the face using two keyed hashes.
    key: [u64; 2],
    /// Sums glyph advances after rounding them to layout units.
    width: f32,
    /// Pairs source byte offsets with individual glyph advances in pixels.
    clusters: Vec<(usize, f32)>,
}

/// Retains the exact face chosen by Iced and its reusable shaping state.
struct Face {
    /// Keeps the renderer's font bytes and metrics alive for shaping.
    loaded: Arc<cosmic_text::Font>,
    /// Selects the resolved face inside the font collection.
    index: u32,
    /// Supplies the resolved weight coordinate to variable font shaping.
    weight: f32,
    /// Selects rounding for fonts that request typographic metrics.
    typo_metrics: bool,
    /// Combines typographic ascender, descender and line gap in design units.
    typo_height: f32,
    /// Keeps shaper data only for faces exposing optical sizing.
    optical: Option<Box<harfrust::ShaperData>>,
    /// Reuses the shaping plan while the script, direction and variation key match.
    plan: Option<harfrust::ShapePlan>,
    /// Scopes the bounded measurement caches to this resolved face.
    measurements: Measurements,
}

impl Face {
    /// Probe a digit through Iced and require a resolved glyph with readable font tables.
    fn load(font: Font) -> Self {
        // Ask Iced for the resolved face, including any fallback. The packaged
        // fonts and the renderer's built-in fallback all contain decimal digits.
        let probe = paragraph("0", font, DEFAULT_SIZE);
        let glyph = &probe
            .buffer()
            .layout_runs()
            .next()
            .expect("font probe")
            .glyphs[0];
        let mut system = graphics::font_system().write().expect("Iced font system");
        let index = system
            .raw()
            .db()
            .face(glyph.font_id)
            .expect("loaded font")
            .index;
        let loaded = system
            .raw()
            .get_font(glyph.font_id, glyph.font_weight)
            .expect("resolved font");
        drop(system);
        let face = FontRef::from_index(loaded.data(), index).expect("Iced font tables");
        let os2 = face.os2().ok();
        let typo_metrics = os2.as_ref().is_some_and(|table| {
            table
                .fs_selection()
                .contains(SelectionFlags::USE_TYPO_METRICS)
        });
        let typo_height = os2.map_or(0.0, |table| {
            f32::from(table.s_typo_ascender()) - f32::from(table.s_typo_descender())
                + f32::from(table.s_typo_line_gap())
        });
        let optical = face
            .axes()
            .get_by_tag(Tag::new(b"opsz"))
            .map(|_| Box::new(harfrust::ShaperData::new(&face)));
        Self {
            loaded,
            index,
            weight: f32::from(glyph.font_weight.0),
            typo_metrics,
            typo_height,
            optical,
            plan: None,
            measurements: Measurements::default(),
        }
    }

    /// Return CSS pixels per font design unit at the requested size.
    fn scale(&self, size: f32) -> f32 {
        size / f32::from(self.loaded.metrics().units_per_em)
    }

    /// Shape text into a glyph buffer, honoring the weight and optical size of variable faces.
    fn shape(&mut self, text: &str, size: f32) -> harfrust::GlyphBuffer {
        let mut buffer = BUFFER.with(Cell::take);
        buffer.push_str(text);
        if text.is_ascii() {
            buffer.set_script(harfrust::script::LATIN);
        }
        buffer.guess_segment_properties();
        // Cosmic sets wght. For variable fonts with optical sizing, its own
        // shaper also needs the CSS pixel size so GPOS and HVAR agree.
        let instance;
        let optical;
        let (shaper, variation) = if let Some(data) = &self.optical {
            let face =
                FontRef::from_index(self.loaded.data(), self.index).expect("Iced font tables");
            let location = face
                .axes()
                .location([("wght", self.weight), ("opsz", size)]);
            instance =
                harfrust::ShaperInstance::from_coords(&face, location.coords().iter().copied());
            optical = data.shaper(&face).instance(Some(&instance)).build();
            (&optical, Some(&instance))
        } else {
            (self.loaded.shaper(), None)
        };
        let script = Some(buffer.script());
        let direction = buffer.direction();
        let key = harfrust::ShapePlanKey::new(script, direction).instance(variation);
        let plan = match &self.plan {
            Some(plan) if key.matches(plan) => plan,
            _ => self.plan.insert(harfrust::ShapePlan::new(
                shaper,
                direction,
                script,
                None,
                &[],
            )),
        };
        shaper.shape_with_plan(plan, buffer, &[])
    }
}

// One entry per family and weight used by the site, independent of user text,
// zoom and window size. Invalidate on a change to the renderer's font set.
thread_local! {
    //// Caches each font per thread until the renderer changes its font set.
    static FACES: RefCell<(graphics::Version, HashMap<Font, Face>)> = RefCell::default();
    //// Recycles cleared Unicode scratch space for short shaping runs on this thread.
    static BUFFER: Cell<harfrust::UnicodeBuffer> = Cell::default();
}

/// Borrow a resolved face exclusively for the callback, invalidating stale font entries first.
fn with_face<T>(font: Font, use_face: impl FnOnce(&mut Face) -> T) -> T {
    #[cfg(test)]
    load_test_fonts();
    let version = graphics::font_system()
        .read()
        .expect("Iced font system")
        .version();
    FACES.with_borrow_mut(|(cached, faces)| {
        if *cached != version {
            faces.clear();
            *cached = version;
        }
        use_face(faces.entry(font).or_insert_with(|| Face::load(font)))
    })
}

/// Firefox's FreeType backend rounds OS/2 typographic metrics to the nearest
/// pixel. Otherwise use the outward-rounded hhea ascent and descent.
pub(super) fn metrics(font: Font, size: f32, line_height: f32) -> Metrics {
    with_face(font, |face| {
        let key = (size.to_bits(), line_height.to_bits());
        if let Some(&metrics) = face.measurements.lines.get(&key) {
            return metrics;
        }
        let design = face.loaded.metrics();
        let em = pixel_size(size);
        let scale = face.scale(em);
        let extent = |value: f32| {
            let px = value * scale;
            if face.typo_metrics {
                px.round()
            } else {
                pixel_size(px).ceil()
            }
        };
        let ascent = extent(design.ascent);
        let height = ascent + extent(-design.descent);
        let normal = (face.typo_height * scale).round().max(height);
        let line_height = if line_height > 0.0 {
            app_px(line_height)
        } else if normal == em.round() {
            em.round() * 1.2
        } else {
            normal
        };
        let leading = line_height - height;
        let above = ((leading * UNITS).round() * 0.5).trunc() / UNITS;
        let metrics = Metrics {
            line_height,
            baseline: ascent + above,
            native_baseline: (line_height + (design.ascent + design.descent) * face.scale(size))
                * 0.5,
            leading: (above, leading - above),
        };
        let lines = &mut face.measurements.lines;
        if lines.len() >= METRIC_SLOTS {
            lines.clear();
        }
        lines.insert(key, metrics);
        metrics
    })
}

/// Trim the line box to the inline element's actual text box.
pub(super) fn inline_edges(font: Font, size: f32, line_height: f32) -> (f32, f32) {
    metrics(font, size, line_height).leading
}

/// Single-line text-control content width, before padding and border.
pub(super) fn input_width(font: Font, size: f32, columns: u32) -> f32 {
    let size = pixel_size(size);
    let (character, padding) = with_face(font, |face| {
        let key = size.to_bits();
        if let Some(&input) = face.measurements.inputs.get(&key) {
            return input;
        }
        let scale = face.scale(size);
        let design = face.loaded.metrics();
        let font = FontRef::from_index(face.loaded.data(), face.index).expect("Iced font tables");
        let location = font
            .axes()
            .location([("wght", face.weight), ("opsz", size)]);
        let glyphs = font.glyph_metrics(FontSize::unscaled(), &location);
        let chars = font.charmap();
        let width = |c| {
            chars
                .map(c)
                .and_then(|id| glyphs.advance_width(id))
                .unwrap_or_default()
                * scale
        };
        let mut average = pixel_size(design.average_width.unwrap_or_default() * scale).round();
        if design.x_height.unwrap_or_default() == 0.0 {
            average = average.max(width('x'));
        }
        let character = (average.max(width('0')) * UNITS).ceil() / UNITS;
        let maximum = (design.max_width.unwrap_or_default() * scale).round();
        let padding = if maximum - character > 1.0 {
            (maximum.min(character * 2.0) - 4.0).max(0.0).round()
        } else {
            0.0
        };
        let inputs = &mut face.measurements.inputs;
        if inputs.len() >= METRIC_SLOTS {
            inputs.clear();
        }
        inputs.insert(key, (character, padding));
        (character, padding)
    });
    columns as f32 * character + padding
}

/// Emit cluster offsets and rounded advances, delegating mixed directions and fallback fonts to
/// Iced.
fn shape(
    face: &mut Face,
    content: &str,
    font: Font,
    size: f32,
    mut glyph: impl FnMut(usize, f32),
) -> f32 {
    let mut total = 0.0_f64;
    let mut emit = |offset, width: f32| {
        let units = (width * UNITS).round();
        total += f64::from(units);
        glyph(offset, units / UNITS);
    };
    // Let Iced handle mixed directions and fallback faces. A homogeneous
    // Latin run can be shaped directly with the retained font and scratch.
    if let Some(p) = (!content.is_ascii()).then(|| paragraph(content, font, size))
        && (face.optical.is_none()
            || p.buffer().layout_runs().any(|run| {
                run.rtl
                    || run
                        .glyphs
                        .iter()
                        .any(|g| g.level.is_rtl() || g.font_id != face.loaded.id())
            }))
    {
        for run in p.buffer().layout_runs() {
            for glyph in run.glyphs {
                emit(glyph.start, glyph.w);
            }
        }
    } else {
        let buffer = face.shape(content, size);
        let scale = face.scale(size);
        for (info, pos) in buffer.glyph_infos().iter().zip(buffer.glyph_positions()) {
            emit(info.cluster as usize, pos.x_advance as f32 * scale);
        }
        if content.len() <= LABEL_BYTES {
            BUFFER.with(|scratch| scratch.set(buffer.clear()));
        }
    }
    (total / f64::from(UNITS)) as f32
}

/// Share measurements of a short label by dual fingerprint, replacing a conflicting direct-mapped
/// slot.
fn label(content: &str, font: Font, size: f32) -> Rc<Run> {
    with_face(font, |face| {
        let key = face
            .measurements
            .hashes
            .each_ref()
            .map(|hash| hash.hash_one((size.to_bits(), content)));
        let slot = key[0] as usize % LABEL_SLOTS;
        let labels = &mut face.measurements.labels;
        if labels.is_empty() {
            labels.resize(LABEL_SLOTS, None);
        } else if let Some(run) = &labels[slot]
            && run.key == key
        {
            return Rc::clone(run);
        }
        let mut clusters = Vec::with_capacity(content.len());
        let width = shape(face, content, font, size, |offset, width| {
            clusters.push((offset, width));
        });
        let run = Rc::new(Run {
            key,
            width,
            clusters,
        });
        face.measurements.labels[slot] = Some(Rc::clone(&run));
        run
    })
}

/// Measure one collapsed inline run. Report each glyph's UTF-8 cluster
/// offset and its advance in CSS pixels, in renderer run order.
pub(super) fn measure(
    content: &str,
    font: Font,
    size: f32,
    mut glyph: impl FnMut(usize, f32),
) -> f32 {
    let size = pixel_size(size);
    if content.is_empty() {
        return 0.0;
    }
    if content.len() > LABEL_BYTES {
        return with_face(font, |face| shape(face, content, font, size, glyph));
    }
    let run = label(content, font, size);
    for &(offset, width) in &run.clusters {
        glyph(offset, width);
    }
    run.width
}

/// Measure text width in pixels, bypassing the label cache for empty or oversized strings.
pub(super) fn advance(content: &str, font: Font, size: f32) -> f32 {
    if content.is_empty() || content.len() > LABEL_BYTES {
        return measure(content, font, size, |_, _| {});
    }
    label(content, font, pixel_size(size)).width
}

#[cfg(test)]
pub(super) fn load_test_fonts() {
    static LOAD: std::sync::Once = std::sync::Once::new();
    LOAD.call_once(|| {
        let mut system = graphics::font_system().write().unwrap();
        for bytes in iced_fluent_theme::font::load()
            .into_iter()
            .chain(super::FONT_ASSETS.map(std::borrow::Cow::Borrowed))
        {
            system.load_font(bytes);
        }
    });
}

#[cfg(test)]
mod tests {
    use super::*;
    use iced_fluent_theme::font::REGULAR;

    #[test]
    fn line_boxes_follow_face_metrics_and_share_fractional_leading() {
        load_test_fonts();
        for (font, size, height, baseline) in [
            (SERIF, DEFAULT_SIZE, 19.0, 15.0),
            (SERIF, 15.0, 18.0, 14.0),
            (CONTROL, CONTROL_SIZE, 17.0, 13.0),
            (REGULAR, 14.0, 17.0, 14.0),
        ] {
            let normal = metrics(font, size, 0.0);
            assert_eq!((normal.line_height, normal.baseline), (height, baseline));
            for leading in [-3.0, 5.0] {
                let explicit = metrics(font, size, height + leading);
                assert_eq!(explicit.baseline, baseline + leading * 0.5);
            }
        }
        let text = metrics(REGULAR, 14.0, 20.0);
        assert_eq!(inline_edges(REGULAR, 16.0, 22.0), (1.0, 1.0));
        assert_eq!(inline_edges(REGULAR, 14.0, 14.0), (-1.5, -1.5));
        for scale in [1.0, 1.25, 2.0] {
            let top = text.paint_top(7.0, scale);
            assert_eq!(
                (top * scale).round() + (text.native_baseline * scale).round(),
                ((7.0 + text.baseline) * scale).round()
            );
        }
    }

    #[test]
    fn optical_sizes_and_cluster_widths_match_browser_advances() {
        load_test_fonts();
        let text = "AV TTo Wéligature office";
        for (font, size, width) in [
            (SERIF, DEFAULT_SIZE, 200.6),
            (CONTROL, CONTROL_SIZE, 160.28334),
            (REGULAR, 14.0, 163.85),
            (REGULAR, 16.0, 185.41667),
            (REGULAR, 22.0, 247.06667),
        ] {
            assert!((advance(text, font, size) - width).abs() < APP_UNIT * 0.5);
        }
        let mut offsets = Vec::new();
        let width = measure("fié", CONTROL, CONTROL_SIZE, |i, _| offsets.push(i));
        assert_eq!(offsets, [0, 2]);
        assert_eq!(width, advance("fié", CONTROL, 10.0 * 96.0 / 72.0));
    }

    #[test]
    fn text_input_size_counts_columns_before_edges() {
        load_test_fonts();
        for (columns, width) in [
            (1, 21.48333),
            (10, 97.83333),
            (20, 182.66667),
            (50, 437.16667),
        ] {
            let actual = input_width(CONTROL, CONTROL_SIZE, columns);
            assert!((actual - width).abs() < APP_UNIT * 0.5);
        }
        assert_eq!(input_width(REGULAR, 14.0, 20), 194.0);
    }
}
