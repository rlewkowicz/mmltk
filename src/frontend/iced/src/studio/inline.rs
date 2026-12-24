//! Inline formatting for a single uninterrupted sequence of text and boxes.
//! Indexes belong to the caller. Layout never changes their order or identity.
use super::style::Style;
use super::typography::{self, APP_UNIT, Metrics};
use iced::advanced::{Renderer as _, text, widget};
use iced::{Font, Point, Rectangle, alignment::Horizontal};
use std::ops::Range;
use unicode_bidi::{Level, ParagraphBidiInfo};
use unicode_linebreak::{BreakOpportunity, linebreaks};
use unicode_segmentation::UnicodeSegmentation;

pub(super) fn space(byte: u8) -> bool {
    matches!(byte, b' ' | b'\n' | b'\t' | b'\r' | 0x0c)
}

#[derive(Clone, Copy, Debug)]
pub(super) struct Item<'a> {
    pub(super) index: usize,
    pub(super) nowrap: bool,
    pub(super) content: Content<'a>,
}

#[derive(Clone, Copy, Debug)]
pub(super) enum Content<'a> {
    Text {
        text: &'a str,
        font: Font,
        size: f32,
        metrics: Metrics,
    },
    /// Includes margins. The baseline is measured from the top margin edge.
    Atomic {
        width: f32,
        height: f32,
        baseline: f32,
    },
}

#[derive(Clone, Debug)]
pub(super) struct Fragment {
    pub(super) index: usize,
    pub(super) line: usize,
    /// Byte ranges in the original item and in Paragraph::text, respectively.
    /// Collapsed spaces with longer sources have their own fragment.
    pub(super) source: Range<usize>,
    pub(super) text: Range<usize>,
    pub(super) x: f32,
    pub(super) y: f32,
    pub(super) width: f32,
    pub(super) height: f32,
    pub(super) baseline: f32,
    margin: [f32; 2],
}

#[derive(Clone, Debug, Default)]
pub(super) struct Layout {
    pub(super) width: f32,
    pub(super) height: f32,
    pub(super) first_baseline: Option<f32>,
    pub(super) last_baseline: Option<f32>,
    pub(super) fragments: Vec<Fragment>,
}

/// Place a text leaf after its ordinary Iced layout. The enclosing decorators
/// preserve the text's origin. Fragments share a coordinate space with origin.
pub(super) fn place(
    mut tree: &mut widget::Tree,
    renderer: &iced::Renderer,
    paragraph: &Paragraph,
    fragments: &[Fragment],
    origin: Point,
    style: Style,
) -> bool {
    type State = widget::text::State<<iced::Renderer as text::Renderer>::Paragraph>;
    let state = loop {
        if let widget::tree::State::Some(value) = &mut tree.state
            && let Some(state) = value.downcast_mut::<State>()
        {
            break state;
        }
        let [child] = tree.children.as_mut_slice() else {
            return false;
        };
        tree = child;
    };
    let font = style.font().unwrap_or(iced_fluent_theme::font::REGULAR);
    let metrics = typography::metrics(font, style.font_size, style.line_height);
    let rendered = match (fragments.first(), fragments.last()) {
        (Some(first), Some(last)) => &paragraph.text[first.text.start..last.text.end],
        _ => "",
    };
    state.place_fragments(
        typography::run(
            font,
            style.font_size,
            text::LineHeight::Absolute(metrics.line_height.into()),
            renderer.scale_factor(),
        ),
        metrics,
        rendered,
        fragments.iter().map(|part| widget::text::FragmentLayout {
            source: part.source.clone(),
            text: &paragraph.text[part.text.clone()],
            line: part.line,
            bounds: Rectangle {
                x: part.x - origin.x,
                y: part.y - origin.y,
                width: part.width,
                height: part.height,
            },
        }),
    );
    true
}

#[derive(Clone, Debug)]
pub(super) struct Paragraph {
    pub(super) text: String,
    pub(super) min_width: f32,
    pub(super) max_width: f32,
    pieces: Vec<Piece>,
}

// Source and rendered bytes have equal lengths except for an atom or a
// multi-byte sequence of collapsible whitespace rendered as a single space.
struct Span {
    slot: usize,
    source: Range<usize>,
    text: Range<usize>,
    margin: [f32; 2],
}

fn normalize(items: &[Item<'_>]) -> (String, Vec<Span>) {
    let mut text = String::new();
    let mut spans = Vec::<Span>::with_capacity(items.len());
    let mut pending = None;
    let mut push = |slot, source: Range<usize>, value: &str| {
        let start = text.len();
        text.push_str(value);
        if let Some(last) = spans.last_mut()
            && last.slot == slot
            && last.source.end == source.start
            && last.source.len() == last.text.len()
            && source.len() == value.len()
        {
            last.text.end = text.len();
            last.source.end = source.end;
        } else {
            spans.push(Span {
                slot,
                source,
                text: start..text.len(),
                margin: [0.; 2],
            });
        }
    };
    let mut leading = true;
    for (slot, item) in items.iter().enumerate() {
        // U+FFFC participates in line breaking and bidi resolution. Its
        // fragment has empty text and the widget supplies the actual width.
        let value = match item.content {
            Content::Text { text, .. } => text,
            Content::Atomic { .. } => "\u{fffc}",
        };
        let mut offset = 0;
        for bytes in value.as_bytes().chunk_by(|a, b| space(*a) == space(*b)) {
            let range = offset..offset + bytes.len();
            offset = range.end;
            if space(bytes[0]) {
                if !leading {
                    pending.get_or_insert((slot, range));
                }
                continue;
            }
            if let Some((slot, range)) = pending.take() {
                push(slot, range, " ");
            }
            let source = if matches!(item.content, Content::Atomic { .. }) {
                0..0
            } else {
                range.clone()
            };
            push(slot, source, &value[range]);
            leading = false;
        }
    }
    (text, spans)
}

#[derive(Clone, Copy, Default)]
struct Cluster {
    width: f32,
    start: bool,
}

fn shape(text: &str, spans: &[Span], items: &[Item<'_>]) -> Vec<Cluster> {
    let mut clusters = vec![Cluster::default(); text.len()];
    let face = |span: &Span| match items[span.slot].content {
        Content::Text { font, size, .. } => Some((font, size)),
        Content::Atomic { .. } => None,
    };
    for group in spans.chunk_by(|a, b| {
        a.margin[1] == 0. && b.margin[0] == 0. && face(a).is_some() && face(a) == face(b)
    }) {
        let first = &group[0];
        let start = first.text.start;
        let end = group.last().unwrap().text.end;
        match items[first.slot].content {
            Content::Atomic { width, .. } => clusters[start] = Cluster { width, start: true },
            Content::Text { font, size, .. } => {
                typography::measure(&text[start..end], font, size, |byte, width| {
                    let cluster = &mut clusters[start + byte];
                    cluster.start = true;
                    cluster.width += width;
                });
                // A ligature can straddle a paint or source boundary. Allocate
                // its advance among graphemes, leaving the remainder on the last.
                let mut resolved = start;
                for span in &group[1..] {
                    let edge = span.text.start;
                    if edge < resolved || clusters[edge].start {
                        continue;
                    }
                    let Some(base) = clusters[start..edge].iter().rposition(|c| c.start) else {
                        continue;
                    };
                    let base = start + base;
                    resolved = edge + clusters[edge..end].iter().take_while(|c| !c.start).count();
                    let glyph = &text[base..resolved];
                    let count = glyph.graphemes(true).count();
                    let total = clusters[base].width;
                    let part = ((total / APP_UNIT).round() / count as f32).floor() * APP_UNIT;
                    for (i, (byte, _)) in glyph.grapheme_indices(true).enumerate() {
                        clusters[base + byte].width = if i + 1 == count {
                            total - i as f32 * part
                        } else {
                            part
                        };
                    }
                }
            }
        }
    }
    clusters
}

// Break opportunities belong to the complete normalized paragraph. Splitting
// off a span for style or ownership alone never allows a wrap.
#[derive(Clone, Debug)]
struct Piece {
    index: usize,
    source: Range<usize>,
    text: Range<usize>,
    width: f32,
    margin: [f32; 2],
    height: f32,
    baseline: f32,
    level: Level,
    after: Option<BreakOpportunity>,
    space: bool,
}

impl Paragraph {
    pub(super) fn new(items: &[Item<'_>]) -> Self {
        Self::with_margins(items, |_| [0.; 2])
    }

    pub(super) fn with_margins(items: &[Item<'_>], edges: impl Fn(usize) -> [f32; 2]) -> Self {
        let (text, mut spans) = normalize(items);
        // An inline box owns two horizontal edges even when its text
        // fragments over several lines. A nonzero edge also interrupts
        // kerning. Atomic boxes already include their margins.
        for run in spans.chunk_by_mut(|a, b| a.slot == b.slot) {
            let item = items[run[0].slot];
            if matches!(item.content, Content::Text { .. }) {
                let [left, right] = edges(item.index);
                run[0].margin[0] = left;
                run.last_mut().unwrap().margin[1] = right;
            }
        }
        let mut pieces = Vec::with_capacity(spans.len());
        let clusters = shape(&text, &spans, items);
        let levels =
            (!text.is_ascii()).then(|| ParagraphBidiInfo::new(&text, Some(Level::ltr())).levels);
        let level = |i| levels.as_ref().map_or(Level::ltr(), |levels| levels[i]);
        let mut breaks = linebreaks(&text).peekable();
        for span in spans {
            let item = items[span.slot];
            let (height, baseline) = match item.content {
                Content::Text { metrics, .. } => (metrics.line_height, metrics.baseline),
                Content::Atomic {
                    height, baseline, ..
                } => (height, baseline),
            };
            let mut start = span.text.start;
            let mut width = 0.0_f64;
            for (at, ch) in text[span.text.clone()].char_indices() {
                let at = at + span.text.start;
                let end = at + ch.len_utf8();
                width += f64::from(clusters[at].width);
                let after = breaks
                    .next_if(|&(offset, _)| offset == end)
                    .map(|(_, kind)| kind)
                    // In normal white-space a collapsed space can wrap
                    // even before punctuation such as a solidus.
                    .or_else(|| (ch == ' ').then_some(BreakOpportunity::Allowed))
                    .filter(|kind| {
                        *kind == BreakOpportunity::Mandatory
                            || (!item.nowrap && clusters[end].start)
                    });
                if end < span.text.end
                    && after.is_none()
                    && ch != ' '
                    && text.as_bytes()[end] != b' '
                    && level(start) == level(end)
                {
                    continue;
                }
                let source = span.source.start + (start - span.text.start)
                    ..span.source.end - (span.text.end - end);
                pieces.push(Piece {
                    index: item.index,
                    source,
                    text: if span.source.is_empty() {
                        start..start
                    } else {
                        start..end
                    },
                    width: width as f32,
                    margin: [
                        if start == span.text.start {
                            span.margin[0]
                        } else {
                            0.
                        },
                        if end == span.text.end {
                            span.margin[1]
                        } else {
                            0.
                        },
                    ],
                    height,
                    baseline,
                    level: level(start),
                    after,
                    space: ch == ' ',
                });
                width = 0.0;
                start = end;
            }
        }
        drop(breaks);
        let mut min_width = 0.0_f32;
        let mut max_width = 0.0_f32;
        let mut line = 0.0;
        for group in groups(&pieces) {
            min_width = min_width.max(group.visible as f32);
            if group.mandatory {
                max_width = max_width.max((line + group.visible) as f32);
                line = 0.0;
            } else {
                line += group.width;
            }
        }
        Self {
            text,
            min_width,
            max_width,
            pieces,
        }
    }

    pub(super) fn layout(&self, width: f32, strut: Metrics, align: Horizontal) -> Layout {
        let mut output = Layout::default();
        let mut first = 0;
        let mut used = 0.0;
        for group in groups(&self.pieces) {
            if group.range.start > first && (used + group.visible) as f32 > width {
                output.push(&self.pieces[first..group.range.start], width, strut, align);
                first = group.range.start;
                used = 0.0;
            }
            used += group.width;
            if group.mandatory {
                output.push(&self.pieces[first..group.range.end], width, strut, align);
                first = group.range.end;
                used = 0.0;
            }
        }
        output
    }
}

struct Group {
    range: Range<usize>,
    width: f64,
    visible: f64,
    mandatory: bool,
}

fn groups(pieces: &[Piece]) -> impl Iterator<Item = Group> {
    let mut end = 0;
    pieces
        .split_inclusive(|piece| piece.after.is_some())
        .map(move |group| {
            let first = end;
            end += group.len();
            let last = group.last().unwrap();
            let width = group
                .iter()
                .map(|p| f64::from(p.width) + f64::from(p.margin[0]) + f64::from(p.margin[1]))
                .sum::<f64>();
            Group {
                range: first..end,
                width,
                visible: if last.space {
                    width - f64::from(last.width)
                } else {
                    width
                },
                mandatory: last.after == Some(BreakOpportunity::Mandatory),
            }
        })
}

impl Layout {
    fn push(&mut self, pieces: &[Piece], width: f32, strut: Metrics, align: Horizontal) {
        let (pieces, mut used) = match pieces {
            [rest @ .., last] if last.space => (rest, f64::from(last.margin[0] + last.margin[1])),
            _ => (pieces, 0.0),
        };
        if pieces.is_empty() {
            return;
        }
        let first = self.fragments.len();
        let line = self.fragments.last().map_or(0, |f| f.line + 1);
        let mut above = strut.baseline;
        let mut below = strut.line_height - above;
        // Intrinsic queries consume line extents and baselines only.
        let measure = super::intrinsic_measurement();
        let mut levels = (!measure && pieces.iter().any(|p| p.level.is_rtl())).then(Vec::new);
        for run in pieces.chunk_by(|a, b| {
            a.index == b.index
                && a.level == b.level
                && a.source.len() == a.text.len()
                && b.source.len() == b.text.len()
                && a.source.end == b.source.start
        }) {
            let start = &run[0];
            let end = run.last().unwrap();
            let advance = run.iter().map(|part| f64::from(part.width)).sum::<f64>();
            if let Some(levels) = &mut levels {
                levels.push(start.level);
            }
            above = above.max(start.baseline);
            below = below.max(start.height - start.baseline);
            let margin = [start.margin[0], end.margin[1]];
            used += advance + f64::from(margin[0]) + f64::from(margin[1]);
            if measure {
                continue;
            }
            self.fragments.push(Fragment {
                index: start.index,
                line,
                source: start.source.start..end.source.end,
                text: start.text.start..end.text.end,
                x: 0.0,
                y: 0.0,
                width: advance as f32,
                margin,
                height: start.height,
                baseline: start.baseline,
            });
        }
        let baseline = self.height + above;
        self.first_baseline.get_or_insert(baseline);
        self.last_baseline = Some(baseline);
        self.height = baseline + below;
        self.width = self.width.max(used as f32);
        if measure {
            return;
        }
        let remaining = if width.is_finite() {
            (width - used as f32).max(0.0)
        } else {
            0.0
        };
        let mut x = f64::from(match align {
            Horizontal::Left => 0.0,
            Horizontal::Center => ((remaining / APP_UNIT).round() * 0.5).floor() * APP_UNIT,
            Horizontal::Right => remaining,
        });
        let order = levels.map(|levels| ParagraphBidiInfo::reorder_visual(&levels));
        let fragments = &mut self.fragments[first..];
        for i in 0..fragments.len() {
            let piece = &mut fragments[order.as_ref().map_or(i, |order| order[i])];
            x += f64::from(piece.margin[0]);
            piece.x = x as f32;
            piece.y = baseline - piece.baseline;
            x += f64::from(piece.width) + f64::from(piece.margin[1]);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::typography::{DEFAULT_SIZE, SERIF, advance, load_test_fonts, metrics};
    use super::*;

    fn strut() -> Metrics {
        load_test_fonts();
        metrics(SERIF, DEFAULT_SIZE, 0.0)
    }

    fn text(index: usize, text: &str) -> Item<'_> {
        Item {
            index,
            nowrap: false,
            content: Content::Text {
                text,
                font: SERIF,
                size: DEFAULT_SIZE,
                metrics: strut(),
            },
        }
    }

    fn atom(index: usize) -> Item<'static> {
        Item {
            index,
            nowrap: false,
            content: Content::Atomic {
                width: 40.0,
                height: 30.0,
                baseline: 20.0,
            },
        }
    }

    fn width(text: &str) -> f32 {
        advance(text, SERIF, DEFAULT_SIZE)
    }

    fn close(a: f32, b: f32) {
        assert!((a - b).abs() < APP_UNIT * 0.5, "{a} differs from {b}");
    }

    #[test]
    fn whitespace_keeps_origin_and_disappears_at_line_edges() {
        let empty = Paragraph::new(&[text(0, "\t\r"), text(1, "  \n")]);
        let layout = empty.layout(50.0, strut(), Horizontal::Left);
        assert_eq!((layout.first_baseline, layout.height), (None, 0.0));
        assert!(layout.fragments.is_empty());
        let p = Paragraph::new(&[text(2, "  one\r\n "), text(9, ""), text(4, "\t two  ")]);
        assert_eq!(p.text, "one two");
        let wide = p.layout(p.max_width, strut(), Horizontal::Left);
        let [a, gap, b] = wide.fragments.as_slice() else {
            panic!("{wide:?}")
        };
        assert_eq!((a.index, gap.index, b.index), (2, 2, 4));
        assert_eq!(a.source, 2..5);
        assert_eq!(gap.source, 5..8);
        assert_eq!(&p.text[gap.text.clone()], " ");
        assert_eq!(b.source, 2..5);
        let narrow = p.layout(p.min_width, strut(), Horizontal::Left);
        assert_eq!(narrow.fragments.len(), 2);
        assert_eq!(narrow.fragments[1].line, 1);
        assert_eq!(narrow.fragments[1].x, 0.0);
        close(narrow.width, width("one").max(width("two")));
    }

    #[test]
    fn split_words_share_shaping_and_wrap_only_at_legal_boundaries() {
        let p = Paragraph::new(&[text(1, "A"), text(2, "V of"), text(3, "fice")]);
        close(p.max_width, width("AV office"));
        close(p.min_width, width("office"));
        let all = p.layout(p.max_width, strut(), Horizontal::Left);
        assert_eq!(all.height, strut().line_height);
        let wrapped = p.layout(p.max_width - APP_UNIT, strut(), Horizontal::Left);
        assert_eq!(wrapped.height, 2.0 * strut().line_height);
        let parts = &wrapped.fragments;
        assert_eq!(
            parts.iter().map(|p| p.line).collect::<Vec<_>>(),
            [0, 0, 1, 1]
        );
        close(parts[2].width + parts[3].width, width("office"));
        assert_eq!(&p.text[parts[1].text.clone()], "V");
        assert_eq!(parts[2].source, 2..4);
        let long = p.layout(1.0, strut(), Horizontal::Center);
        close(long.width, p.min_width);
        assert_eq!(long.fragments[2].x, 0.0);
    }

    #[test]
    fn nowrap_and_nonbreaking_spaces_keep_unbreakable_content_together() {
        let p = Paragraph::new(&[
            Item {
                nowrap: true,
                ..text(0, "first second")
            },
            text(1, " third\u{a0}fourth"),
        ]);
        let layout = p.layout(1.0, strut(), Horizontal::Left);
        assert_eq!(layout.fragments.len(), 2);
        assert_eq!(layout.fragments[1].line, 1);
        assert_eq!(
            &p.text[layout.fragments[1].text.clone()],
            "third\u{a0}fourth"
        );
        close(
            p.min_width,
            width("first second").max(width("third\u{a0}fourth")),
        );
    }

    #[test]
    fn atom_and_text_share_a_baseline_and_wrap_as_independent_units() {
        let p = Paragraph::new(&[text(1, "a"), atom(2), text(3, "b")]);
        close(p.min_width, 40.0);
        close(p.max_width, width("a") + 40.0 + width("b"));
        let wide = p.layout(p.max_width + 24.0, strut(), Horizontal::Center);
        assert_eq!(wide.first_baseline, Some(20.0));
        assert_eq!(wide.last_baseline, wide.first_baseline);
        assert_eq!(wide.height, 30.0);
        for part in &wide.fragments {
            assert_eq!(part.y + part.baseline, 20.0);
        }
        close(wide.fragments[0].x, 12.0);
        let atom = &wide.fragments[1];
        assert!(atom.text.is_empty() && atom.source.is_empty());
        assert_eq!((atom.y, atom.width, atom.height), (0.0, 40.0, 30.0));
        let narrow = p.layout(40.0, strut(), Horizontal::Right);
        assert_eq!(narrow.height, 30.0 + strut().line_height * 2.0);
        let [first, atom, last] = narrow.fragments.as_slice() else {
            panic!()
        };
        assert_eq!((first.line, atom.line, last.line), (0, 1, 2));
        close(last.x + last.width, 40.0);
        assert_eq!(narrow.last_baseline, Some(last.y + last.baseline));
    }

    #[test]
    fn mixed_styles_and_parent_strut_contribute_above_and_below() {
        let tall = metrics(typography::CONTROL, 18.0, 38.0);
        let p = Paragraph::new(&[
            text(7, "ab"),
            Item {
                index: 8,
                nowrap: false,
                content: Content::Text {
                    text: "cd",
                    font: typography::CONTROL,
                    size: 18.0,
                    metrics: tall,
                },
            },
        ]);
        let parent = metrics(SERIF, 28.0, 33.0);
        close(p.min_width, p.max_width);
        let narrow = p.layout(2.0, parent, Horizontal::Left);
        let above = parent.baseline.max(tall.baseline);
        let below = (parent.line_height - parent.baseline).max(tall.line_height - tall.baseline);
        assert_eq!(narrow.first_baseline, Some(above));
        assert_eq!(narrow.height, above + below);
        assert_eq!(narrow.fragments[0].y, above - strut().baseline);
        assert_eq!(narrow.fragments[1].y, above - tall.baseline);
    }

    #[test]
    fn bidi_reorders_text_and_atoms_without_changing_source_order() {
        let p = Paragraph::new(&[text(11, "אב"), atom(15), text(33, "גד")]);
        let line = p.layout(f32::INFINITY, strut(), Horizontal::Left);
        let [first, atom, last] = line.fragments.as_slice() else {
            panic!()
        };
        assert_eq!((first.index, atom.index, last.index), (11, 15, 33));
        assert_eq!(last.x, 0.0);
        close(atom.x, last.width);
        close(first.x, atom.x + atom.width);
    }
}
