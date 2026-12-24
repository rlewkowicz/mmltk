//! A containing layout can split one retained Text across differently placed
//! line fragments. Keep selection offsets in the original string throughout.
use super::*;
use std::ops::Range;

/// Position of the baseline in the requested line box and in the renderer's
/// own line box. Both distances are measured from the top of the line.
#[derive(Clone, Copy, Debug)]
pub struct LineMetrics {
    pub line_height: f32,
    pub baseline: f32,
    pub native_baseline: f32,
    /// Space above and below the glyph metrics inside the line box.
    pub leading: (f32, f32),
}

impl LineMetrics {
    /// Snap the absolute baseline once. The renderer rounds the local
    /// baseline separately from the integral device-space origin.
    pub fn paint_top(self, y: f32, scale: f32) -> f32 {
        (((y + self.baseline) * scale).round() - (self.native_baseline * scale).round()) / scale
    }
}

/// One visible, single-line range. Positions are local to the text widget.
/// A substituted space may represent a longer whitespace range in the source.
pub struct FragmentLayout<'a> {
    pub source: Range<usize>,
    pub text: &'a str,
    pub line: usize,
    pub bounds: Rectangle,
}

struct Fragment<P: Paragraph> {
    source: Range<usize>,
    line: usize,
    bounds: Rectangle,
    // A single, unchanged line shares the widget's ordinary paragraph.
    shaped: Option<paragraph::Plain<P>>,
}

impl<P: Paragraph> Fragment<P> {
    fn raw<'a>(&'a self, base: &'a P) -> &'a P {
        self.shaped.as_ref().map_or(base, paragraph::Plain::raw)
    }

    fn scale(&self, paragraph: &P) -> f32 {
        let width = paragraph.min_width();
        if width > 0.0 && self.bounds.width > 0.0 {
            self.bounds.width / width
        } else {
            1.0
        }
    }

    fn collapsed(&self) -> bool {
        self.shaped
            .as_ref()
            .is_some_and(|p| p.content().len() != self.source.len())
    }
}

pub(super) struct Positioned<P: Paragraph> {
    pub(super) active: bool,
    metrics: LineMetrics,
    fragments: Vec<Fragment<P>>,
    normalized: Option<String>,
    scratch: Vec<Rectangle>,
}

impl<P: Paragraph> State<P> {
    pub(super) fn positions(&self) -> Option<&Positioned<P>> {
        self.positioned.as_deref().filter(|p| p.active)
    }

    /// One logical value for inspection, independent of wrapping. Selection
    /// offsets and clipboard operations continue to use the original source.
    pub fn rendered_text(&self) -> Option<&str> {
        let placed = self.positions()?;
        Some(
            placed
                .normalized
                .as_deref()
                .unwrap_or_else(|| &self.paragraph.content()[placed.source()]),
        )
    }

    /// Apply externally computed line breaks after ordinary text layout. The
    /// rendered string includes inter-word spaces dropped at soft wraps. The
    /// next ordinary layout resets placement but retains paragraph storage.
    pub fn place_fragments<'a>(
        &mut self,
        text: text::Text<(), P::Font>,
        metrics: LineMetrics,
        rendered: &str,
        fragments: impl IntoIterator<Item = FragmentLayout<'a>>,
    ) {
        let placed = self.positioned.get_or_insert_with(|| {
            Box::new(Positioned {
                active: true,
                metrics,
                fragments: Vec::new(),
                normalized: None,
                scratch: Vec::new(),
            })
        });
        placed.active = true;
        placed.metrics = metrics;
        let base = self.paragraph.raw();
        let mut used = 0;
        for part in fragments {
            debug_assert!(self.paragraph.content().get(part.source.clone()).is_some());
            if used == placed.fragments.len() {
                placed.fragments.push(Fragment {
                    source: 0..0,
                    line: 0,
                    bounds: Rectangle::default(),
                    shaped: None,
                });
            }
            let item = &mut placed.fragments[used];
            item.source = part.source;
            // Hit and selection boxes follow the text, excluding half-leading
            // at each edge. Negative leading puts ink outside the line box.
            let (above, below) = metrics.leading;
            item.bounds = Rectangle {
                y: part.bounds.y + above,
                height: part.bounds.height - above - below,
                ..part.bounds
            };
            item.line = part.line;
            if self.paragraph.content() == part.text
                && base.min_height() <= metrics.line_height
                && base.font() == text.font
                && base.size() == text.size
                && base.line_height().to_absolute(base.size()).0 == metrics.line_height
                && base.shaping() == text.shaping
                && base.wrapping() == text.wrapping
                && base.ellipsis() == Ellipsis::None
            {
                item.shaped = None;
            } else {
                let _ = item
                    .shaped
                    .get_or_insert_with(Default::default)
                    .update(text.with_content(part.text));
            }
            used += 1;
        }
        placed.fragments.truncate(used);
        // Trimmed or wrapped text normally needs only a slice. Keep a second
        // string only for substitutions within that slice.
        if &self.paragraph.content()[placed.source()] == rendered {
            placed.normalized = None;
        } else {
            rendered.clone_into(placed.normalized.get_or_insert_with(String::new));
        }
        if self.selection().is_some() {
            self.rebuild_selection();
        }
    }
}

impl<P: Paragraph> Positioned<P> {
    fn source(&self) -> Range<usize> {
        match (self.fragments.first(), self.fragments.last()) {
            (Some(first), Some(last)) => first.source.start..last.source.end,
            _ => 0..0,
        }
    }

    fn fragment(&self, point: Point, clamp: bool) -> Option<&Fragment<P>> {
        self.fragments
            .iter()
            .find(|f| f.bounds.contains(point))
            .or_else(|| {
                if !clamp {
                    return None;
                }
                // During a drag choose the nearest line, then the nearest run on it.
                let distance = |f: &Fragment<P>| {
                    let r = f.bounds;
                    let dy = (point.y - point.y.clamp(r.y, r.y + r.height)).abs();
                    let dx = (point.x - point.x.clamp(r.x, r.x + r.width)).abs();
                    (dy, dx)
                };
                self.fragments.iter().min_by(|a, b| {
                    let (ay, ax) = distance(a);
                    let (by, bx) = distance(b);
                    ay.total_cmp(&by).then_with(|| ax.total_cmp(&bx))
                })
            })
    }

    pub(super) fn position(&self, base: &P, point: Point, clamp: bool) -> Option<usize> {
        let fragment = self.fragment(point, clamp)?;
        let raw = fragment.raw(base);
        let bounds = fragment.bounds;
        let local = Point::new(
            (point.x - bounds.x) / fragment.scale(raw),
            self.metrics.line_height * 0.5,
        );
        let hit = if clamp {
            raw.hit_test(local)
        } else {
            raw.hit_test_strict(local)
        };
        let offset = hit.map(text::Hit::cursor)?;
        Some(if fragment.collapsed() && offset > 0 {
            fragment.source.end
        } else {
            fragment.source.start + offset.min(fragment.source.len())
        })
    }

    pub(super) fn line(&self, point: Point) -> Option<(usize, usize)> {
        let line = self.fragment(point, true)?.line;
        let mut pieces = self.fragments.iter().filter(|f| f.line == line);
        let first = pieces.next()?;
        Some((
            first.source.start,
            pieces.next_back().unwrap_or(first).source.end,
        ))
    }

    pub(super) fn select(
        &mut self,
        base: &P,
        start: usize,
        end: usize,
        result: &mut Vec<Rectangle>,
    ) {
        result.clear();
        for fragment in &self.fragments {
            let range = &fragment.source;
            if range.end <= start || end <= range.start {
                continue;
            }
            if fragment.collapsed() || (start <= range.start && end >= range.end) {
                result.push(fragment.bounds);
                continue;
            }
            let raw = fragment.raw(base);
            raw.selection_bounds(
                0,
                start.saturating_sub(range.start),
                0,
                end.min(range.end) - range.start,
                &mut self.scratch,
            );
            let scale = fragment.scale(raw);
            result.extend(self.scratch.iter().map(|r| Rectangle {
                x: fragment.bounds.x + r.x * scale,
                width: r.width * scale,
                ..fragment.bounds
            }));
        }
    }

    pub(super) fn draw<R: text::Renderer<Paragraph = P>>(
        &self,
        base: &P,
        renderer: &mut R,
        bounds: Rectangle,
        color: Color,
        viewport: &Rectangle,
    ) {
        let scale = renderer.scale_factor().unwrap_or(1.0);
        for part in &self.fragments {
            let rect = part.bounds + (bounds.position() - Point::ORIGIN);
            if rect.intersects(viewport) {
                let top = rect.y - self.metrics.leading.0;
                let position = Point::new(rect.x, self.metrics.paint_top(top, scale));
                renderer.fill_paragraph(part.raw(base), position, color, *viewport);
            }
        }
    }
}
