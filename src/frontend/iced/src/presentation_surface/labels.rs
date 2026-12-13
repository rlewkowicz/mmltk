use super::{PlacementGeometry, Program, Surface, WorkspaceViewport, placement_geometry};
use crate::fluent_theme::{Element, Theme};
use iced::advanced::Renderer as _;
use iced::advanced::text::{Paragraph as _, Renderer as _};
use iced::advanced::{Layout, Shell, Widget, layout, mouse, renderer, text, widget};
use iced::{Color, Event, Fill, Point, Rectangle, Size};
use std::cell::RefCell;
use std::sync::Arc;

#[cfg(test)]
thread_local! {
    // Count only this widget's own scheduling decision during composed-page tests.
    pub(crate) static SELF_REQUESTS: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
}

#[derive(Clone, Copy)]
struct CaptionProjection {
    geometry: PlacementGeometry,
    region: [u32; 4],
    input_scale: [f32; 2],
}

impl CaptionProjection {
    fn point(self, x: f32, y: f32) -> Point {
        let [left, top, width, height] = self.region;
        let x = x * self.input_scale[0] - left as f32;
        let y = y * self.input_scale[1] - top as f32;
        Point::new(
            self.geometry.x + x * self.geometry.width / width as f32,
            self.geometry.y + y * self.geometry.height / height as f32,
        )
    }

    fn label_bounds(self, anchor: &crate::generated::AnnotationPoint, width: f32) -> Rectangle {
        Rectangle::new(self.point(anchor.x, anchor.y), Size::new(width, 19.0))
    }

    fn bounds(self, [x, y, width, height]: [u32; 4]) -> Rectangle {
        self.rectangle(Rectangle {
            x: x as f32,
            y: y as f32,
            width: width as f32,
            height: height as f32,
        })
    }

    fn rectangle(self, area: Rectangle) -> Rectangle {
        Rectangle::new(
            self.point(area.x, area.y),
            Size::new(
                area.width * self.input_scale[0] * self.geometry.width / self.region[2] as f32,
                area.height * self.input_scale[1] * self.geometry.height / self.region[3] as f32,
            ),
        )
    }

    fn region_bounds(self, region: &crate::generated::VisualRegion) -> Rectangle {
        self.bounds([region.x, region.y, region.width, region.height])
    }
}

pub(crate) struct GalleryContent {
    pub(crate) metadata: std::sync::Arc<crate::generated::ExploreImageMetadata>,
    captions: CategoryCaptions,
}
impl GalleryContent {
    pub(crate) fn new(metadata: std::sync::Arc<crate::generated::ExploreImageMetadata>) -> Self {
        let captions = CategoryCaptions::new(
            &metadata.dataset.classnames,
            &metadata.dataset.palette,
            metadata.labels.iter().map(|label| label.category),
        );
        Self { metadata, captions }
    }

    pub(crate) fn is_empty(&self) -> bool {
        self.metadata.order.matchingcount == 0
    }
}

pub(crate) struct PredictionContent {
    metadata: ObjectMetadata,
    labels: Vec<PredictionLabel>,
    upscale: Option<std::sync::Arc<crate::generated::UpscaleImageMetadata>>,
    input_scale: [f32; 2],
}
struct PredictionLabel {
    object_index: usize,
    caption: CachedLabel,
}
enum ObjectMetadata {
    Prediction(std::sync::Arc<crate::generated::PredictImageMetadata>),
    Live(std::sync::Arc<crate::generated::LiveImageMetadata>),
}
struct CachedLabel {
    text: String,
    width: f32,
    paragraph: iced::advanced::graphics::text::Paragraph,
    background: Color,
    foreground: Color,
    cell: Option<[u32; 4]>,
}

struct CaptionPlacement {
    background: Rectangle,
    position: Point,
    glyph_clip: Rectangle,
}

// Category identities stay catalog-relative; only referenced names own text
// and paragraphs. Detail selection is folded into the absent index sentinel.
pub(super) struct CategoryCaptions {
    indices: Vec<usize>,
    captions: Vec<CachedLabel>,
}
impl CategoryCaptions {
    pub(super) fn new(
        names: &[crate::generated::ClassName],
        palette: &[crate::generated::AnnotationColor],
        references: impl IntoIterator<Item = u16>,
    ) -> Self {
        let mut indices = vec![usize::MAX; names.len()];
        let mut captions = Vec::new();
        for category in references {
            let category = usize::from(category);
            let Some(index) = indices.get_mut(category) else {
                continue;
            };
            if *index == usize::MAX {
                *index = captions.len();
                captions.push(CachedLabel::new(
                    names[category].value.clone(),
                    palette
                        .get(category)
                        .map_or(Color::TRANSPARENT, class_color),
                ));
            }
        }
        Self { indices, captions }
    }

    fn get(&self, category: usize) -> Option<&CachedLabel> {
        self.captions.get(*self.indices.get(category)?)
    }

    #[cfg(test)]
    pub(super) fn len(&self) -> usize {
        self.captions.len()
    }
}
fn label_text<Content>(content: Content, width: f32) -> text::Text<Content> {
    text::Text {
        content,
        bounds: Size::new(width - 6.0, 19.0),
        size: iced::Pixels(12.0),
        line_height: text::LineHeight::default(),
        font: iced::Font::DEFAULT,
        align_x: text::Alignment::Left,
        align_y: iced::alignment::Vertical::Center,
        shaping: text::Shaping::Advanced,
        wrapping: text::Wrapping::None,
        ellipsis: text::Ellipsis::default(),
        hint_factor: None,
    }
}
impl CachedLabel {
    fn new(text: String, background: Color) -> Self {
        let width = (text.chars().count() as f32 * 7.5 + 8.0).max(20.0);
        let paragraph =
            iced::advanced::graphics::text::Paragraph::with_text(label_text(text.as_str(), width));
        Self {
            text,
            width,
            paragraph,
            background,
            foreground: if background.r * 0.2126 + background.g * 0.7152 + background.b * 0.0722
                > 0.55
            {
                Color::BLACK
            } else {
                Color::WHITE
            },
            cell: None,
        }
    }

    fn place(
        &self,
        bounds: Rectangle,
        clip: Rectangle,
        exclusions: &[Rectangle],
    ) -> Option<CaptionPlacement> {
        let background = bounds.intersection(&clip)?;
        let glyph_clip = if exclusions.is_empty() {
            clip
        } else {
            unblocked_footprint(bounds, self.paragraph.min_bounds(), clip, exclusions)?
        };
        Some(CaptionPlacement {
            background: if self.cell.is_some() {
                background
            } else {
                bounds
            },
            position: Point::new(bounds.x + 3.0, bounds.y + 9.5),
            glyph_clip,
        })
    }

    fn draw(&self, renderer: &mut iced::Renderer, placement: &CaptionPlacement) {
        renderer.fill_quad(
            renderer::Quad {
                bounds: placement.background,
                ..Default::default()
            },
            self.background,
        );
        renderer.fill_paragraph(
            &self.paragraph,
            placement.position,
            self.foreground,
            placement.glyph_clip,
        );
    }
}
impl PredictionContent {
    pub(crate) fn new(
        metadata: impl Into<std::sync::Arc<crate::generated::PredictImageMetadata>>,
    ) -> Self {
        Self::prepare(ObjectMetadata::Prediction(metadata.into()))
    }
    pub(crate) fn from_live(metadata: std::sync::Arc<crate::generated::LiveImageMetadata>) -> Self {
        Self::prepare(ObjectMetadata::Live(metadata))
    }
    fn prepare(metadata: ObjectMetadata) -> Self {
        let (source, preview) = match &metadata {
            ObjectMetadata::Prediction(value) => (&value.labels, Some(&value.preview)),
            ObjectMetadata::Live(value) => (&value.labels, None),
        };
        let labels = source
            .iter()
            .enumerate()
            .filter(|(_, item)| {
                preview.is_none_or(|policy| {
                    policy.labels
                        && (item.authored || item.confidence >= policy.confidencethreshold)
                })
            })
            .map(|(object_index, item)| {
                let text = if item.authored {
                    item.name.clone()
                } else {
                    match item.classdomain {
                        crate::generated::ClassReferenceDomain::Foreground => {
                            format!("{} {}", item.name, item.confidence)
                        }
                        crate::generated::ClassReferenceDomain::RawOutputSlot => {
                            format!("Raw slot {} {}", item.classreference, item.confidence)
                        }
                    }
                };
                PredictionLabel {
                    object_index,
                    caption: CachedLabel::new(text, class_color(&item.color)),
                }
            })
            .collect();
        Self {
            metadata,
            labels,
            upscale: None,
            input_scale: [1.0; 2],
        }
    }
    pub(crate) fn objects(&self) -> &[crate::generated::VisualObjectLabel] {
        match &self.metadata {
            ObjectMetadata::Prediction(value) => &value.labels,
            ObjectMetadata::Live(value) => &value.labels,
        }
    }
    pub(crate) fn preview(&self) -> Option<&crate::generated::PredictionRunPreview> {
        match &self.metadata {
            ObjectMetadata::Prediction(value) => Some(&value.preview),
            ObjectMetadata::Live(_) => None,
        }
    }
    pub(crate) fn live_metadata(
        &self,
    ) -> Option<&std::sync::Arc<crate::generated::LiveImageMetadata>> {
        match &self.metadata {
            ObjectMetadata::Live(value) => Some(value),
            ObjectMetadata::Prediction(_) => None,
        }
    }
    fn projection(&self, geometry: PlacementGeometry, region: [u32; 4]) -> CaptionProjection {
        CaptionProjection {
            geometry,
            region,
            input_scale: self.input_scale,
        }
    }
    pub(crate) fn analyzed(&self) -> Option<bool> {
        match &self.metadata {
            ObjectMetadata::Live(value) => Some(value.analyzed),
            _ => None,
        }
    }
    pub(super) fn input_document(&self) -> &crate::generated::VisualDocumentFacts {
        match &self.metadata {
            ObjectMetadata::Prediction(value) => &value.document,
            ObjectMetadata::Live(value) => &value.document,
        }
    }
    pub(crate) fn input_frame(&self) -> &crate::generated::VisualFrame {
        match &self.metadata {
            ObjectMetadata::Prediction(value) => &value.frame,
            ObjectMetadata::Live(value) => &value.frame,
        }
    }
    pub(crate) fn frame(&self) -> &crate::generated::VisualFrame {
        self.upscale
            .as_ref()
            .map_or_else(|| self.input_frame(), |value| &value.frame)
    }
    pub(crate) fn identity(&self) -> (u64, u64) {
        let frame = match &self.metadata {
            ObjectMetadata::Prediction(value) => &value.frame,
            ObjectMetadata::Live(value) => &value.frame,
        };
        (
            crate::generated::presentation_source_session(frame.source.kind),
            match &self.metadata {
                ObjectMetadata::Prediction(value) => value.contentidentity,
                ObjectMetadata::Live(value) => value.frame.revision,
            },
        )
    }
    pub(crate) fn with_upscale(
        mut self,
        upscale: std::sync::Arc<crate::generated::UpscaleImageMetadata>,
    ) -> Self {
        let input = &self.input_frame().extent;
        self.input_scale = [
            upscale.frame.extent.width as f32 / input.width as f32,
            upscale.frame.extent.height as f32 / input.height as f32,
        ];
        self.upscale = Some(upscale);
        self
    }
}

pub(crate) struct ValidationContent {
    pub(crate) metadata: std::sync::Arc<crate::generated::ValidationImageMetadata>,
    labels: [Vec<(usize, usize, crate::generated::AnnotationBox, CachedLabel)>; 2],
    pub(crate) upscale: Option<std::sync::Arc<crate::generated::UpscaleImageMetadata>>,
}
impl ValidationContent {
    pub(crate) fn new(
        metadata: impl Into<std::sync::Arc<crate::generated::ValidationImageMetadata>>,
    ) -> Self {
        let metadata = metadata.into();
        let mut labels: [Vec<_>; 2] = std::array::from_fn(|_| Vec::new());
        for (sample_index, sample) in metadata.samples.iter().enumerate().filter(|(_, sample)| {
            sample.available
                && (!metadata.detail || metadata.selected.as_ref() == Some(&sample.identity))
        }) {
            for (label_index, label) in sample.labels.iter().enumerate() {
                if !label.groundtruth && !(label.confidence >= metadata.display.confidencethreshold)
                {
                    continue;
                }
                let mut bounds = label.box_.clone();
                for point in [&mut bounds.first, &mut bounds.second] {
                    point.x = sample.crop.x as f32
                        + point.x * sample.crop.width as f32 / sample.pixelextent.width as f32;
                    point.y = sample.crop.y as f32
                        + point.y * sample.crop.height as f32 / sample.pixelextent.height as f32;
                }
                labels[usize::from(!label.groundtruth)].push((
                    sample_index,
                    label_index,
                    bounds,
                    {
                        let [r, g, b] = label.rgb.0;
                        let mut cached =
                            CachedLabel::new(label.name.clone(), Color::from_rgb8(r, g, b));
                        cached.cell = Some(if metadata.detail {
                            [
                                0,
                                0,
                                metadata.frame.extent.width,
                                metadata.frame.extent.height,
                            ]
                        } else {
                            let width = metadata.frame.extent.width / 2;
                            let height = metadata.frame.extent.height / 3;
                            [
                                sample_index as u32 % 2 * width,
                                sample_index as u32 / 2 * height,
                                width,
                                height,
                            ]
                        });
                        cached
                    },
                ));
            }
        }
        Self {
            metadata,
            labels,
            upscale: None,
        }
    }
    pub(crate) fn frame(&self) -> &crate::generated::VisualFrame {
        self.upscale
            .as_ref()
            .map_or(&self.metadata.frame, |value| &value.frame)
    }
    pub(crate) fn with_upscale(
        mut self,
        upscale: std::sync::Arc<crate::generated::UpscaleImageMetadata>,
    ) -> Self {
        let scale_x = upscale.frame.extent.width as f32 / self.metadata.frame.extent.width as f32;
        let scale_y = upscale.frame.extent.height as f32 / self.metadata.frame.extent.height as f32;
        for (_, _, bounds, cached) in self.labels.iter_mut().flatten() {
            if let Some(cell) = &mut cached.cell {
                cell[0] = (cell[0] as f32 * scale_x) as u32;
                cell[1] = (cell[1] as f32 * scale_y) as u32;
                cell[2] = (cell[2] as f32 * scale_x) as u32;
                cell[3] = (cell[3] as f32 * scale_y) as u32;
            }
            for point in [&mut bounds.first, &mut bounds.second] {
                point.x *= scale_x;
                point.y *= scale_y;
            }
        }
        self.upscale = Some(upscale);
        self
    }
}

#[derive(Clone)]
pub(crate) enum Source {
    Gallery(std::sync::Arc<GalleryContent>, bool),
    Detail(super::DetailContent, bool),
    Prediction(std::sync::Arc<PredictionContent>),
    LiveRegions {
        content: std::sync::Arc<PredictionContent>,
        rectangles: Vec<(crate::generated::VisualRegion, bool, bool)>,
        resize_handles: bool,
        continue_drag: Option<bool>,
    },
    Validation(std::sync::Arc<ValidationContent>, bool, bool),
    Hidden,
}

impl Source {
    fn prediction(&self) -> Option<&Arc<PredictionContent>> {
        match self {
            Self::Prediction(content) | Self::LiveRegions { content, .. } => Some(content),
            _ => None,
        }
    }

    fn caption_layers(&self) -> [Self; 2] {
        match self {
            Self::Validation(content, gt, det) => [
                if *gt && content.metadata.overlays.groundtruthlayer {
                    Self::Validation(content.clone(), true, false)
                } else {
                    Self::Hidden
                },
                if *det && content.metadata.overlays.predictionlayer {
                    Self::Validation(content.clone(), false, true)
                } else {
                    Self::Hidden
                },
            ],
            _ => [self.clone(), Self::Hidden],
        }
    }
    fn visit(
        &self,
        mut label: impl FnMut(
            u16,
            &crate::generated::AnnotationBox,
            &str,
            &crate::generated::AnnotationColor,
            usize,
            Option<&crate::generated::ExploreOverlay>,
            &CachedLabel,
        ),
    ) {
        match self {
            Self::Gallery(snapshot, true) => {
                for item in &snapshot.metadata.labels {
                    if let (Some(name), Some(color)) = (
                        snapshot.captions.get(item.category as usize),
                        snapshot
                            .metadata
                            .dataset
                            .palette
                            .get(item.category as usize),
                    ) {
                        label(
                            item.category,
                            &item.box_,
                            &name.text,
                            color,
                            snapshot.metadata.dataset.classnames.len(),
                            Some(&snapshot.metadata.overlay),
                            name,
                        );
                    }
                }
            }
            Self::Detail(content, true) => {
                let scene = content.scene();
                let overlay = content.overlay();
                for object in &scene.objects {
                    if !object.enabled {
                        continue;
                    }
                    if let (Some(name), Some(color)) = (
                        content.labels.get(object.category as usize),
                        scene.palette.get(object.category as usize),
                    ) {
                        label(
                            object.category,
                            &object.box_,
                            &name.text,
                            color,
                            scene.categories.len(),
                            Some(overlay),
                            name,
                        );
                    }
                }
            }
            Self::Validation(content, ground_truth, predictions) => {
                let visible = [
                    *ground_truth && content.metadata.overlays.groundtruthlayer,
                    *predictions && content.metadata.overlays.predictionlayer,
                ];
                let [mut gt, mut det] = std::array::from_fn(|layer| {
                    let labels = &content.labels[layer];
                    labels
                        .iter()
                        .take(if visible[layer] { labels.len() } else { 0 })
                        .peekable()
                });
                // Combined diagnostic visits retain source order; each paint layer
                // advances only its own collection and owns no copied captions.
                loop {
                    let next = match (gt.peek(), det.peek()) {
                        (Some(left), Some(right)) if (left.0, left.1) <= (right.0, right.1) => {
                            gt.next()
                        }
                        (Some(_), Some(_)) => det.next(),
                        (Some(_), None) => gt.next(),
                        (None, Some(_)) => det.next(),
                        (None, None) => break,
                    };
                    let (sample, index, bounds, cached) = next.expect("nonempty caption layer");
                    let item = &content.metadata.samples[*sample].labels[*index];
                    label(
                        item.category as u16,
                        bounds,
                        &cached.text,
                        &item.color,
                        0,
                        None,
                        cached,
                    );
                }
            }
            _ => {}
        }
    }
}

pub(crate) fn view<'a, Message: 'a>(
    mut program: Program<Message>,
    source: Source,
    repaint: bool,
) -> Element<'a, Message> {
    program.live_capture = source
        .prediction()
        .and_then(|content| content.live_metadata())
        .map(|image| image.capture.clone());
    let surface = program.surface;
    let placement = program.placement;
    let transform_surface = program.surface;
    let show_fps = program.show_fps;
    let control_id = program.control_id;
    Element::new(Labelled {
        child: iced::widget::shader(program)
            .width(Fill)
            .height(Fill)
            .into(),
        surface,
        transform_surface,
        placement,
        source,
        repaint,
        show_fps,
        control_id,
    })
}

struct Labelled<'a, Message> {
    child: Element<'a, Message>,
    surface: Surface,
    transform_surface: Surface,
    placement: super::Placement,
    source: Source,
    repaint: bool,
    show_fps: bool,
    control_id: &'static str,
}

#[derive(Clone, Copy, PartialEq)]
struct CaptionView {
    frame: Option<super::FrameReady>,
    geometry: PlacementGeometry,
    region: [u32; 4],
    clip: Rectangle,
    scale_factor: Option<f32>,
}

#[derive(Default)]
struct CaptionLayout {
    current: Option<(std::sync::Weak<PredictionContent>, CaptionView)>,
    exclusions: Vec<Rectangle>,
    visible: Vec<(usize, CaptionPlacement)>,
    crop_mask: CropMask,
    masked: Vec<Rectangle>,
    #[cfg(test)]
    preparations: usize,
}

// Layout changes rebuild the complement of the applied crops. Incoming frames
// reuse these small rectangles; pixels and inference buffers remain untouched.
#[derive(Default)]
struct CropMask {
    geometry: Option<crate::generated::LiveFrameGeometry>,
    gaps: Vec<Rectangle>,
    scratch: Vec<Rectangle>,
}

impl CropMask {
    fn update(&mut self, capture: Option<&crate::generated::LiveFrameGeometry>) {
        if self.geometry.as_ref() == capture {
            return;
        }
        self.geometry = capture.cloned();
        self.gaps.clear();
        let Some(capture) = capture.filter(|c| !c.preview && !c.cropregions.is_empty()) else {
            return;
        };
        let sampled = &capture.sampled;
        self.gaps.push(Rectangle::new(
            Point::ORIGIN,
            Size::new(sampled.width as f32, sampled.height as f32),
        ));
        for crop in &capture.cropregions {
            let area = Rectangle {
                x: crop.x as f32 - sampled.x as f32,
                y: crop.y as f32 - sampled.y as f32,
                width: crop.width as f32,
                height: crop.height as f32,
            };
            self.scratch.clear();
            for gap in &self.gaps {
                let Some(overlap) = gap.intersection(&area) else {
                    self.scratch.push(*gap);
                    continue;
                };
                self.scratch.extend(
                    [
                        Rectangle {
                            height: overlap.y - gap.y,
                            ..*gap
                        },
                        Rectangle {
                            y: overlap.y + overlap.height,
                            height: gap.y + gap.height - overlap.y - overlap.height,
                            ..*gap
                        },
                        Rectangle {
                            y: overlap.y,
                            width: overlap.x - gap.x,
                            height: overlap.height,
                            ..*gap
                        },
                        Rectangle {
                            x: overlap.x + overlap.width,
                            y: overlap.y,
                            width: gap.x + gap.width - overlap.x - overlap.width,
                            height: overlap.height,
                        },
                    ]
                    .into_iter()
                    .filter(|r| r.width > 0.0 && r.height > 0.0),
                );
            }
            std::mem::swap(&mut self.gaps, &mut self.scratch);
        }
    }
}

impl CaptionLayout {
    fn prepare(&mut self, content: &Arc<PredictionContent>, view: CaptionView) {
        // The prepared content owns the exact paragraphs, style and paired metadata.
        // The weak reference keeps its allocation identity distinct
        // even if the content is released before the next draw.
        if self.current.as_ref().is_some_and(|(previous, last_view)| {
            previous.as_ptr() == Arc::as_ptr(content) && *last_view == view
        }) {
            return;
        }
        self.current = Some((Arc::downgrade(content), view));
        self.exclusions.clear();
        self.visible.clear();
        self.masked.clear();
        #[cfg(test)]
        {
            self.preparations += 1;
        }
        let projection = content.projection(view.geometry, view.region);
        self.crop_mask
            .update(content.live_metadata().map(|image| &image.capture));
        self.masked
            .extend(self.crop_mask.gaps.iter().map(|r| projection.rectangle(*r)));
        if content.labels.is_empty() {
            return;
        }
        self.exclusions.extend_from_slice(&self.masked);
        if let Some(live) = content.live_metadata() {
            self.exclusions.extend(
                live.background
                    .iter()
                    .map(|area| projection.region_bounds(area)),
            );
        }
        let objects = content.objects();
        for (index, label) in content.labels.iter().enumerate() {
            let anchor = &objects[label.object_index].box_.first;
            let bounds = projection.label_bounds(anchor, label.caption.width);
            if let Some(placement) = label.caption.place(bounds, view.clip, &self.exclusions) {
                self.visible.push((index, placement));
            }
        }
    }
}

fn unblocked_footprint(
    bounds: Rectangle,
    glyphs: Size,
    clip: Rectangle,
    exclusions: &[Rectangle],
) -> Option<Rectangle> {
    // Clip both background and overhanging/fallback glyphs before testing the actual
    // visible footprint against regions projected in the same coordinate system.
    let footprint = Rectangle {
        width: bounds.width.max(glyphs.width + 6.0),
        height: bounds.height.max(glyphs.height),
        ..bounds
    }
    .intersection(&clip)?;
    (!exclusions.iter().any(|area| footprint.intersects(area))).then_some(footprint)
}

impl<Message> Widget<Message, Theme, iced::Renderer> for Labelled<'_, Message> {
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<RefCell<CaptionLayout>>()
    }
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(RefCell::new(CaptionLayout::default()))
    }
    fn diff(&mut self, tree: &mut widget::Tree) {
        if self.source.prediction().is_none() {
            *tree
                .state
                .downcast_mut::<RefCell<CaptionLayout>>()
                .get_mut() = CaptionLayout::default();
        }
        tree.diff_children(std::slice::from_mut(&mut self.child));
    }
    fn size(&self) -> Size<iced::Length> {
        self.child.as_widget().size()
    }
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &iced::Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        self.child
            .as_widget_mut()
            .layout(&mut tree.children[0], renderer, limits)
    }
    // CLEANUP-IGNORE: Iced requires this update signature; label redraw scheduling and StatusText interaction are independent.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &iced::Renderer,
        shell: &mut Shell<'_, Message>,
        viewport: &Rectangle,
    ) {
        if let Source::LiveRegions {
            continue_drag: Some(compatible),
            ..
        } = &self.source
        {
            let state = tree.children[0].state.downcast_mut::<WorkspaceViewport>();
            state.viewport.rebind_pointer(self.surface, *compatible);
        }
        self.child.as_widget_mut().update(
            &mut tree.children[0],
            event,
            layout,
            cursor,
            renderer,
            shell,
            viewport,
        );
        // Input, offers, layout and exposure already wake the window. Only a
        // visible ongoing presentation or a drawable meter needs its next frame.
        // The gallery's empty panel completely covers its still-mounted atlas.
        if matches!(
            event,
            Event::Window(iced::window::Event::RedrawRequested(_))
        ) && !matches!(&self.source, Source::Gallery(content, _) if content.is_empty())
            && layout.bounds().intersection(viewport).is_some_and(|clip| {
                clip.width > 0.0
                    && clip.height > 0.0
                    && (self.repaint
                        || (self.show_fps && crate::workspace_fps::visible(clip))
                        || super::renderer::drawing_fallback(self.surface, self.placement))
            })
        {
            #[cfg(test)]
            SELF_REQUESTS.set(SELF_REQUESTS.get() + 1);
            shell.request_redraw();
        }
    }
    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &iced::Renderer,
    ) -> mouse::Interaction {
        self.child.as_widget().mouse_interaction(
            &tree.children[0],
            layout,
            cursor,
            viewport,
            renderer,
        )
    }
    // CLEANUP-IGNORE: Iced requires this draw signature; workspace labels own their image geometry and retained surface state.
    fn draw(
        &self,
        tree: &widget::Tree,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        self.child.as_widget().draw(
            &tree.children[0],
            renderer,
            theme,
            style,
            layout,
            cursor,
            viewport,
        );
        let state = tree.children[0].state.downcast_ref::<WorkspaceViewport>();
        self.draw_labels(
            state,
            tree.state.downcast_ref::<RefCell<CaptionLayout>>(),
            renderer,
            theme,
            layout,
            viewport,
        );
        if self.show_fps
            && let Some(meter) = &state.fps
            && let Some(clip) = layout.bounds().intersection(viewport)
        {
            // Iced batches parent-layer quads before its shader primitives.
            // Keep both meter background and glyphs above the workspace image.
            renderer.with_layer(clip, |renderer| {
                crate::workspace_fps::draw(renderer, theme, meter, clip, self.control_id);
            });
        }
    }
}

impl<Message> Labelled<'_, Message> {
    fn draw_labels(
        &self,
        state: &WorkspaceViewport,
        prediction_layout: &RefCell<CaptionLayout>,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        layout: Layout<'_>,
        viewport: &Rectangle,
    ) {
        if matches!(
            self.source,
            Source::Hidden | Source::Gallery(_, false) | Source::Detail(_, false)
        ) {
            return;
        }
        let mut bounds = layout.bounds();
        let mut placement = self.placement;
        if let Source::Gallery(snapshot, _) = &self.source {
            bounds.y += super::gallery::row_offset(placement, &snapshot.metadata, bounds.width);
            placement = super::gallery::placement(&snapshot.metadata);
        }
        let Some(geometry) = placement_geometry(
            bounds,
            self.surface.display_extent(),
            placement,
            state.viewport.live_transform(
                self.transform_surface,
                self.source
                    .prediction()
                    .and_then(|content| content.live_metadata())
                    .map(|image| &image.capture),
            ),
        ) else {
            return;
        };
        let image_bounds = Rectangle {
            x: geometry.x,
            y: geometry.y,
            width: geometry.width,
            height: geometry.height,
        };
        let Some(clip) = layout
            .bounds()
            .intersection(viewport)
            .and_then(|clip| clip.intersection(&image_bounds))
        else {
            return;
        };
        super::gallery::observe_theme(theme);
        let mut region = self.surface.content_region();
        if matches!(self.source, Source::Gallery(..)) {
            let extent = placement.logical_extent(self.surface.content_extent());
            region = [0, 0, extent.0, extent.1];
        }
        if let Source::LiveRegions {
            content,
            rectangles,
            resize_handles,
            ..
        } = &self.source
        {
            let projection = content.projection(geometry, region);
            renderer.with_layer(clip, |renderer| {
                for (rect, selected, enabled) in rectangles {
                    let bounds = projection.region_bounds(rect);
                    let color = if *selected {
                        Color::WHITE
                    } else if *enabled {
                        Color::from_rgb8(60, 190, 225)
                    } else {
                        Color::from_rgb8(130, 130, 130)
                    };
                    renderer.fill_quad(
                        renderer::Quad {
                            bounds,
                            border: iced::Border {
                                color,
                                width: if *selected { 2.0 } else { 1.0 },
                                ..Default::default()
                            },
                            ..Default::default()
                        },
                        Color::TRANSPARENT,
                    );
                    if *selected && *resize_handles {
                        let source = Rectangle {
                            x: 0.0,
                            y: 0.0,
                            width: rect.width as f32,
                            height: rect.height as f32,
                        };
                        let scale_x = bounds.width / source.width;
                        let scale_y = bounds.height / source.height;
                        for h in super::geometry::handle_rectangles(source) {
                            let mark = Rectangle {
                                x: bounds.x + h.x * scale_x,
                                y: bounds.y + h.y * scale_y,
                                width: h.width * scale_x,
                                height: h.height * scale_y,
                            };
                            renderer.fill_quad(
                                renderer::Quad {
                                    bounds: mark,
                                    ..Default::default()
                                },
                                color,
                            );
                        }
                    }
                }
            });
        }
        if let Some(content) = self.source.prediction() {
            let mut captions = prediction_layout.borrow_mut();
            captions.prepare(
                content,
                CaptionView {
                    frame: self.surface.frame,
                    geometry,
                    region,
                    clip,
                    scale_factor: renderer.scale_factor(),
                },
            );
            renderer.with_layer(clip, |renderer| {
                for bounds in &captions.masked {
                    renderer.fill_quad(
                        renderer::Quad {
                            bounds: *bounds,
                            ..Default::default()
                        },
                        Color::BLACK,
                    );
                }
                for (index, placement) in &captions.visible {
                    content.labels[*index].caption.draw(renderer, placement);
                }
            });
            return;
        }
        // Separate Iced layers keep Det backgrounds above GT glyphs too:
        // the renderer batches a layer's quads before its text.
        let projection = CaptionProjection {
            geometry,
            region,
            input_scale: [1.0; 2],
        };
        for source in self
            .source
            .caption_layers()
            .into_iter()
            .filter(|source| !matches!(source, Source::Hidden))
        {
            renderer.with_layer(clip, |renderer| {
                source.visit(
                    |category, bounds, _name, _color, catalog_count, overlay, cached| {
                        let rect = projection.label_bounds(&bounds.first, cached.width);
                        let Some(label_clip) = cached.cell.map_or(Some(clip), |cell| {
                            projection.bounds(cell).intersection(&clip)
                        }) else {
                            return;
                        };
                        let Some(placement) = cached.place(rect, label_clip, &[]) else {
                            return;
                        };
                        cached.draw(renderer, &placement);
                        if crate::integration_control::reporting_enabled()
                            && let Some(frame) = self.surface.frame
                            && let Some(overlay) = overlay
                        {
                            crate::integration_control::report_viewer_label(
                                category,
                                cached.background,
                                catalog_count,
                                overlay,
                                frame,
                                matches!(self.source, Source::Detail(..)),
                            );
                        }
                    },
                );
            });
        }
    }
}

pub(crate) fn class_color(color: &crate::generated::AnnotationColor) -> Color {
    let hue = color.hue.rem_euclid(360.0) / 60.0;
    let chroma = color.value * color.saturation;
    let secondary = chroma * (1.0 - (hue.rem_euclid(2.0) - 1.0).abs());
    let (r, g, b) = match hue as u32 {
        0 => (chroma, secondary, 0.0),
        1 => (secondary, chroma, 0.0),
        2 => (0.0, chroma, secondary),
        3 => (0.0, secondary, chroma),
        4 => (secondary, 0.0, chroma),
        _ => (chroma, 0.0, secondary),
    };
    let minimum = color.value - chroma;
    Color::from_rgb(r + minimum, g + minimum, b + minimum)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn applied_live_crops_mask_the_offset_gaps_and_keep_the_source_clean() {
        use crate::generated::{VisualExtent, VisualRegion};
        use crate::view_model::test_support::{live_image, screen_editing};
        let mut metadata = live_image(&screen_editing(), 1, false);
        metadata.capture.sourceextent = VisualExtent {
            width: 1920,
            height: 1080,
        };
        metadata.capture.sampled = VisualRegion {
            x: 344,
            y: 274,
            width: 1232,
            height: 482,
        };
        metadata.capture.cropregions = crate::view_model::test_support::offset_live_crops();
        let content = Arc::new(PredictionContent::from_live(Arc::new(metadata)));
        let mut layout = CaptionLayout::default();
        let view = caption_view(
            Rectangle {
                x: 10.0,
                y: 20.0,
                width: 616.0,
                height: 241.0,
            },
            [0, 0, 1232, 482],
        );
        layout.prepare(&content, view);
        assert_eq!(layout.masked.len(), 3);
        for expected in [
            Rectangle {
                x: 10.0,
                y: 20.0,
                width: 200.0,
                height: 25.0,
            },
            Rectangle {
                x: 426.0,
                y: 20.0,
                width: 200.0,
                height: 25.0,
            },
            Rectangle {
                x: 226.0,
                y: 236.0,
                width: 184.0,
                height: 25.0,
            },
        ] {
            assert!(layout.masked.contains(&expected), "missing {expected:?}");
        }
        let preparations = layout.preparations;
        layout.prepare(&content, view);
        assert_eq!(layout.preparations, preparations);
        let mut preview = content.live_metadata().unwrap().as_ref().clone();
        preview.capture.preview = true;
        layout.prepare(
            &Arc::new(PredictionContent::from_live(Arc::new(preview))),
            view,
        );
        assert!(layout.masked.is_empty());
        layout.prepare(&content, view);
        assert_eq!(layout.masked.len(), 3);
        assert_eq!(
            content.live_metadata().unwrap().capture.cropregions.len(),
            3
        );
    }

    fn caption_view(geometry: Rectangle, region: [u32; 4]) -> CaptionView {
        CaptionView {
            frame: None,
            geometry,
            region,
            clip: geometry,
            scale_factor: Some(1.0),
        }
    }

    fn prediction_label(index: usize, confidence: f32) -> crate::generated::VisualObjectLabel {
        use crate::generated::*;
        VisualObjectLabel {
            box_: AnnotationBox {
                first: AnnotationPoint {
                    x: 10.0 * index as f32,
                    y: 2.0,
                },
                second: AnnotationPoint {
                    x: 10.0 * index as f32 + 5.0,
                    y: 7.0,
                },
            },
            classreference: index as i32,
            classdomain: ClassReferenceDomain::Foreground,
            confidence,
            authored: false,
            color: AnnotationColor {
                hue: 60.0 * index as f32,
                saturation: 1.0,
                value: 1.0,
            },
            skeleton: VisualSkeleton {
                schema: ClassKeypointSchema {
                    names: Vec::new(),
                    skeleton: Vec::new(),
                    horizontalflip: Vec::new(),
                    okssigmas: Vec::new(),
                },
                joints: Vec::new(),
            },
            name: format!("object-{index}"),
        }
    }

    #[test]
    fn live_caption_clip_excludes_glyphs_extending_into_a_background_region() {
        use crate::view_model::test_support::{live_image, screen_editing};
        let mut metadata = live_image(&screen_editing(), 1, false);
        metadata.background.push(crate::generated::VisualRegion {
            x: 30,
            y: 10,
            width: 4,
            height: 4,
        });
        metadata.labels = vec![prediction_label(0, 0.5), prediction_label(2, 0.75)];
        metadata.labels[1].box_.first.x = 60.0;
        metadata.labels[1].box_.second.x = 70.0;
        let metadata = Arc::new(metadata);
        let original = PredictionContent::from_live(metadata.clone());
        let frame = &metadata.frame;
        let mut enlarged = frame.clone();
        let factor = crate::generated::UpscaleImageMetadata::OUTPUT_SCALE;
        enlarged.source.kind = crate::generated::PresentationSourceKind::Upscale;
        enlarged.extent = frame.extent.checked_scale(factor).unwrap();
        enlarged.content = frame.content.checked_scale(factor).unwrap();
        let derived = PredictionContent::from_live(metadata.clone()).with_upscale(
            std::sync::Arc::new(crate::generated::UpscaleImageMetadata {
                kernel: crate::generated::UpscaleKernel::Default,
                input: frame.clone(),
                preparedextent: frame.extent.clone(),
                preparedcontent: frame.content.clone(),
                frame: enlarged,
                scene: crate::view_model::test_support::bootstrapped()
                    .annotation
                    .snapshot
                    .unwrap()
                    .ui
                    .scene,
            }),
        );
        let canvas = Rectangle {
            x: 0.0,
            y: 0.0,
            width: 100.0,
            height: 100.0,
        };
        let label = Rectangle {
            x: 0.0,
            y: 4.0,
            width: 22.0,
            height: 19.0,
        };
        let mut layout = CaptionLayout::default();
        for (content, scale) in [(original, 1), (derived, factor)] {
            let content = Arc::new(content);
            let view = caption_view(canvas, [0, 0, 100 * scale, 100 * scale]);
            layout.prepare(&content, view);
            assert_eq!(layout.visible.len(), 1);
            assert_eq!(layout.visible[0].0, 1);
            assert_eq!(layout.visible[0].1.background.x, 60.0);
            assert_eq!(layout.exclusions.len(), 1);
            assert_eq!(
                layout.exclusions[0],
                Rectangle {
                    x: 30.0,
                    y: 10.0,
                    width: 4.0,
                    height: 4.0
                }
            );
            let footprint = |width, clip| {
                unblocked_footprint(label, Size::new(width, 19.0), clip, &layout.exclusions)
            };
            assert!(footprint(36.0, canvas).is_none());
            assert!(footprint(10.0, canvas).is_some());
            let edge_clip = Rectangle {
                width: 29.0,
                ..canvas
            };
            assert_eq!(
                footprint(36.0, edge_clip),
                Some(Rectangle {
                    width: 29.0,
                    ..label
                })
            );
            let cropped = [10 * scale, 5 * scale, 50 * scale, 50 * scale];
            layout.prepare(
                &content,
                CaptionView {
                    region: cropped,
                    ..view
                },
            );
            assert_eq!(
                layout.exclusions[0],
                Rectangle {
                    x: 40.0,
                    y: 10.0,
                    width: 8.0,
                    height: 8.0
                }
            );
            // Pan and zoom change the projection while the physical source stays fixed.
            let zoomed = Rectangle::new(Point::new(-10.0, -4.0), Size::new(150.0, 150.0));
            let zoomed_view = CaptionView {
                geometry: zoomed,
                ..view
            };
            layout.prepare(&content, zoomed_view);
            assert_eq!(layout.exclusions[0].position(), Point::new(35.0, 11.0));
            assert_eq!(layout.visible[0].1.background.x, 80.0);
            let before = layout.preparations;
            let pair = content.frame();
            let ready = crate::view_model::test_support::physical_frame(
                crate::generated::presentation_source_session(pair.source.kind),
                pair.revision,
                1,
                pair.extent.width,
                pair.extent.height,
            );
            for revision in [1, 2, 2] {
                layout.prepare(
                    &content,
                    CaptionView {
                        frame: Some(super::super::FrameReady {
                            presentation_revision: revision,
                            ..ready
                        }),
                        ..zoomed_view
                    },
                );
                assert_eq!(layout.preparations, before + revision as usize);
            }
        }
    }

    #[test]
    fn retained_live_draws_reuse_placements_and_repaint_current_regions() {
        use crate::generated::VisualRegion;
        use crate::presentation_surface as surface;
        use crate::view_model::test_support::{live_image, live_surface, screen_editing};
        use iced::advanced::renderer::Headless;

        surface::reset_test_releases();
        let mut image = live_image(&screen_editing(), 1, false);
        let mut label = prediction_label(0, 0.75);
        label.name = "人é🙂".into();
        label.box_.first.x = 16.0;
        label.box_.first.y = 12.0;
        label.box_.second.x = 26.0;
        label.box_.second.y = 22.0;
        image.labels.push(label);
        let mut offered = live_surface(&image, 1);
        let frame = offered.frame.unwrap();
        assert!(surface::accept_publication(frame));
        surface::authorize_draw(Some(frame));
        surface::complete_sample(frame);
        let (_, content) = surface::drawable_prediction(offered).unwrap();
        let prediction = Source::Prediction(content.clone());
        let _renderer_cleanup = surface::TestRendererCleanup;
        let mut renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("retained Live captions require the container GPU backend");
        let canvas = Rectangle::with_size(Size::new(128.0, 96.0));
        let limits = layout::Limits::new(canvas.size(), canvas.size());
        let element_for = |source, surface, repaint, show_fps| {
            view(
                Program::<()> {
                    live_capture: None,
                    show_fps,
                    input: None,
                    local: None,
                    publish: None,
                    surface,
                    placement: super::super::Placement::Contain,
                    role: crate::presentation_surface::Role::Viewer,
                    control_id: crate::view::workspace::STABLE_ID,
                },
                source,
                repaint,
            )
        };
        let regions = Source::LiveRegions {
            content: content.clone(),
            rectangles: Vec::new(),
            resize_handles: false,
            continue_drag: None,
        };
        let clipped = Rectangle::new(Point::new(200.0, 0.0), canvas.size());
        let narrow = Rectangle::with_size(Size::new(79.0, 28.0));
        let mut tree = widget::Tree::empty();
        for (source, surface, repaint, fps, clip, next) in [
            (
                Source::Hidden,
                Surface::empty(),
                false,
                false,
                canvas,
                false,
            ),
            (Source::Hidden, Surface::empty(), true, false, canvas, true),
            (prediction.clone(), offered, true, false, canvas, true),
            (regions.clone(), offered, true, false, clipped, false),
            (regions.clone(), offered, true, false, canvas, true),
            (regions, offered, false, false, canvas, false),
            (prediction.clone(), offered, false, true, narrow, false),
            (prediction.clone(), offered, false, true, canvas, true),
            (prediction.clone(), offered, false, false, canvas, false),
            (
                Source::Hidden,
                Surface::empty(),
                false,
                false,
                canvas,
                false,
            ),
        ] {
            let mut element = element_for(source, surface, repaint, fps);
            tree.diff(element.as_widget_mut());
            let node = element
                .as_widget_mut()
                .layout(&mut tree, &renderer, &limits);
            // Keep one tree through the first frame of each transition and
            // through subsequent browser/compositor-initiated exposures.
            for _ in 0..4 {
                let mut messages = Vec::new();
                let mut shell = Shell::new(
                    &iced::window::Headless,
                    iced_runtime::core::shell::Waker::noop(),
                    &mut messages,
                );
                element.as_widget_mut().update(
                    &mut tree,
                    &Event::Window(iced::window::Event::RedrawRequested(
                        iced::time::Instant::now(),
                    )),
                    Layout::new(&node),
                    mouse::Cursor::Unavailable,
                    &renderer,
                    &mut shell,
                    &clip,
                );
                let expected = if next {
                    iced::window::RedrawRequest::NextFrame
                } else {
                    iced::window::RedrawRequest::Wait
                };
                assert_eq!(shell.redraw_request(), expected);
                assert!(shell.is_empty());
            }
        }
        let mut tree = widget::Tree::empty();
        let mut draw = |source, surface, viewport, scale, preparations| {
            let mut element = element_for(source, surface, false, false);
            tree.diff(element.as_widget_mut());
            renderer.reset(canvas);
            renderer.hint(scale);
            let node = element
                .as_widget_mut()
                .layout(&mut tree, &renderer, &limits);
            element.as_widget().draw(
                &tree,
                &mut renderer,
                &crate::fluent_theme::app_theme(false),
                &renderer::Style::default(),
                Layout::new(&node),
                mouse::Cursor::Unavailable,
                &viewport,
            );
            let captions = tree.state.downcast_ref::<RefCell<CaptionLayout>>().borrow();
            assert_eq!(captions.preparations, preparations);
            renderer.screenshot(
                &iced::widget::shader::Viewport::with_physical_size(
                    Size::new(
                        (canvas.width * scale) as u32,
                        (canvas.height * scale) as u32,
                    ),
                    scale,
                ),
                Color::BLACK,
            )
        };
        let rgb = |image: &[u8], x: usize, y: usize| -> [u8; 3] {
            image[(128 * y + x) * 4..(128 * y + x) * 4 + 3]
                .try_into()
                .unwrap()
        };

        offered.crop = Some([0, 0, 128, 96]);
        let first = draw(prediction.clone(), offered, canvas, 1.0, 1);
        assert_eq!(rgb(&first, 17, 13), [255, 0, 0]);
        assert_eq!(draw(prediction.clone(), offered, canvas, 1.0, 1), first);
        let draft = Source::LiveRegions {
            content: content.clone(),
            rectangles: vec![(
                VisualRegion {
                    x: 96,
                    y: 60,
                    width: 24,
                    height: 24,
                },
                false,
                true,
            )],
            resize_handles: false,
            continue_drag: None,
        };
        let mut selected = draft.clone();
        if let Source::LiveRegions { rectangles, .. } = &mut selected {
            rectangles[0].1 = true;
        }
        let outlined = draw(selected.clone(), offered, canvas, 1.0, 1);
        if let Source::LiveRegions { resize_handles, .. } = &mut selected {
            *resize_handles = true;
        }
        let handles = draw(selected, offered, canvas, 1.0, 1);
        assert_ne!(rgb(&outlined, 96, 64), rgb(&first, 96, 64));
        assert_ne!(rgb(&outlined, 94, 72), rgb(&handles, 94, 72));
        let edited = draw(draft, offered, canvas, 1.0, 1);
        assert_eq!(rgb(&edited, 17, 13), [255, 0, 0]);
        assert_ne!(rgb(&edited, 96, 64), rgb(&first, 96, 64));

        offered.crop = Some([8, 0, 128, 96]);
        let moved = draw(prediction.clone(), offered, canvas, 1.0, 2);
        assert_eq!(rgb(&moved, 9, 13), [255, 0, 0]);
        assert_ne!(rgb(&first, 9, 13), rgb(&moved, 9, 13));
        let narrow = Rectangle {
            width: 5.0,
            ..canvas
        };
        let clipped = draw(prediction.clone(), offered, narrow, 1.0, 3);
        assert_ne!(rgb(&clipped, 9, 13), [255, 0, 0]);
        let scaled = draw(prediction.clone(), offered, narrow, 1.5, 4);
        assert_eq!(scaled.len(), 192 * 144 * 4);
        let hidden = draw(Source::Hidden, offered, canvas, 1.0, 0);
        assert_ne!(rgb(&hidden, 9, 13), [255, 0, 0]);
        assert_eq!(draw(prediction.clone(), offered, canvas, 1.0, 1), moved);

        // At this edge the shorter caption fits. Changing the paired glyphs or
        // the committed background on exactly the same frame changes inclusion.
        image.background.push(VisualRegion {
            x: 110,
            y: 15,
            width: 8,
            height: 4,
        });
        let paired =
            |image| Source::Prediction(Arc::new(PredictionContent::from_live(Arc::new(image))));
        let narrow_text = draw(paired(image.clone()), offered, canvas, 1.0, 2);
        assert_eq!(rgb(&narrow_text, 9, 13), [255, 0, 0]);
        let mut wide = image.clone();
        wide.labels[0].name = "WWWWWWWWWWWWWWWW🙂".into();
        let wide_text = draw(paired(wide), offered, canvas, 1.0, 3);
        assert_ne!(rgb(&wide_text, 9, 13), [255, 0, 0]);
        image.background.push(image.frame.content.clone());
        let excluded = draw(paired(image), offered, canvas, 1.0, 4);
        assert_ne!(rgb(&excluded, 9, 13), [255, 0, 0]);
        assert_eq!(draw(prediction, offered, canvas, 1.0, 5), moved);
    }

    #[test]
    fn cached_colors_keep_exact_conversion_and_strict_contrast() {
        for value in [0.0, 0.55, f32::from_bits(0.55f32.to_bits() + 1), 1.0] {
            for hue in [-360.0, 0.0, 60.0, 120.0, 240.0, 359.0, 720.0] {
                let native = crate::generated::AnnotationColor {
                    hue,
                    saturation: 0.7,
                    value,
                };
                let expected = class_color(&native);
                let label = CachedLabel::new("人é🙂".into(), expected);
                assert_eq!(label.background, expected);
                assert_eq!(
                    label.foreground,
                    if expected.r * 0.2126 + expected.g * 0.7152 + expected.b * 0.0722 > 0.55 {
                        Color::BLACK
                    } else {
                        Color::WHITE
                    }
                );
                assert_eq!(label.width, 30.5);
            }
            let background = Color::from_rgb(value, value, value);
            let label = CachedLabel::new(String::new(), background);
            assert_eq!(
                label.foreground,
                if background.r * 0.2126 + background.g * 0.7152 + background.b * 0.0722 > 0.55 {
                    Color::BLACK
                } else {
                    Color::WHITE
                }
            );
        }
    }

    #[test]
    fn validation_confidence_uses_paired_settings_inclusively_and_retains_raw_labels() {
        let original = crate::view_model::test_support::validation_image_metadata();
        for threshold in [0.0, 0.4, 0.75, 1.0, 0.437, 0.0] {
            let mut metadata = original.clone();
            metadata.display.confidencethreshold = threshold;
            let expected = metadata
                .samples
                .iter()
                .filter(|s| s.available)
                .flat_map(|s| &s.labels)
                .filter(|label| !label.groundtruth && label.confidence >= threshold)
                .count();
            let content = ValidationContent::new(metadata);
            assert_eq!(content.labels[1].len(), expected);
            assert_eq!(content.labels[0].len(), 1);
            assert_eq!(content.metadata.samples, original.samples);
        }
    }

    #[test]
    fn validation_labels_cache_paragraphs_and_toggle_each_domain_independently() {
        let content = std::sync::Arc::new(ValidationContent::new(
            crate::view_model::test_support::validation_image_metadata(),
        ));
        assert_eq!(content.labels.iter().map(Vec::len).sum::<usize>(), 2);
        assert!((content.labels[0][0].2.first.x - 51.2).abs() < 0.001);
        assert!((content.labels[0][0].2.first.y - 38.4).abs() < 0.001);
        let pointer = content.labels[0][0].3.text.as_ptr();
        for (gt, predictions, expected) in [
            (true, true, 2),
            (true, false, 1),
            (false, true, 1),
            (false, false, 0),
        ] {
            let mut count = 0;
            Source::Validation(content.clone(), gt, predictions).visit(
                |_, _, name, _, _, _, cached| {
                    assert_eq!(cached.text, name);
                    assert_eq!(name, "paired name");
                    if gt && count == 0 {
                        assert_eq!(name.as_ptr(), pointer);
                    }
                    count += 1;
                },
            );
            assert_eq!(count, expected);
        }
        assert_eq!(content.metadata.samples[0].identity.generation, 7);
        assert!(!content.metadata.samples[2].available);
    }

    #[test]
    fn validation_caption_layers_preserve_order_and_detection_wins_all_visibility_combinations() {
        use iced::advanced::renderer::Headless;
        let mut renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("caption composition requires the container GPU backend");
        let size = Size::new(512.0, 576.0);
        let viewport = Rectangle::with_size(size);
        let node = layout::Node::new(size);
        for detail in [false, true] {
            for flags in 0u8..16 {
                let mut metadata = crate::view_model::test_support::validation_image_metadata();
                metadata.detail = detail;
                metadata.selected = detail.then(|| metadata.samples[0].identity.clone());
                for sample in &mut metadata.samples[1..] {
                    sample.available = false;
                }
                if detail {
                    metadata.samples[0].crop = crate::generated::VisualRegion {
                        x: 0,
                        y: 0,
                        width: 512,
                        height: 576,
                    };
                }
                metadata.overlays.groundtruthlayer = flags & 1 != 0;
                metadata.overlays.predictionlayer = flags & 2 != 0;
                let mut gt = metadata.samples[0].labels[0].clone();
                gt.groundtruth = true;
                gt.rgb.0 = [0, 255, 255];
                gt.name = "MMMMMMMM".into();
                let mut det = gt.clone();
                det.groundtruth = false;
                det.rgb.0 = [255, 0, 0];
                // Spaces leave the Det background unobstructed. Any surviving
                // GT glyph in this rectangle proves incorrect Iced layer order.
                det.name = "        ".into();
                metadata.samples[0].labels = vec![det.clone(), gt.clone(), det, gt];
                let content = std::sync::Arc::new(ValidationContent::new(metadata));
                let source = Source::Validation(content.clone(), flags & 4 != 0, flags & 8 != 0);
                let gt_visible = flags & 5 == 5;
                let det_visible = flags & 10 == 10;
                let expected_caption = |index: usize| {
                    let layer = usize::from(index % 2 == 0);
                    [gt_visible, det_visible][layer]
                        .then(|| content.labels[layer][index / 2].3.text.as_ptr())
                };
                let mut combined = Vec::new();
                source.visit(|_, _, _, _, _, _, cached| combined.push(cached.text.as_ptr()));
                let expected_combined: Vec<_> = (0..4).filter_map(expected_caption).collect();
                assert_eq!(combined, expected_combined);
                let mut seen = Vec::new();
                let mut paragraphs = Vec::new();
                for layer in source.caption_layers() {
                    layer.visit(|_, _, _, _, _, _, cached| {
                        seen.push(cached.background);
                        paragraphs.push(cached.text.as_ptr());
                    });
                }
                let expected_paragraphs: Vec<_> = [1, 3, 0, 2]
                    .into_iter()
                    .filter_map(expected_caption)
                    .collect();
                assert_eq!(paragraphs, expected_paragraphs);
                let expected: Vec<_> = (0..if gt_visible { 2 } else { 0 })
                    .map(|_| Color::from_rgb8(0, 255, 255))
                    .chain(
                        (0..if det_visible { 2 } else { 0 }).map(|_| Color::from_rgb8(255, 0, 0)),
                    )
                    .collect();
                assert_eq!(seen, expected);
                let mut surface = Surface::empty();
                surface.width = 512;
                surface.height = 576;
                let labelled = Labelled::<()> {
                    child: iced::widget::space::horizontal().into(),
                    surface,
                    transform_surface: surface,
                    placement: super::super::Placement::Contain,
                    source,
                    repaint: false,
                    show_fps: false,
                    control_id: "validation.caption.case",
                };
                renderer.reset(viewport);
                labelled.draw_labels(
                    &WorkspaceViewport::default(),
                    &RefCell::default(),
                    &mut renderer,
                    &crate::fluent_theme::app_theme(false),
                    Layout::new(&node),
                    &viewport,
                );
                let pixels = renderer.screenshot(
                    &iced::widget::shader::Viewport::with_physical_size(Size::new(512, 576), 1.0),
                    Color::WHITE,
                );
                let pixel = |x: usize, y: usize| -> [u8; 3] {
                    pixels[(y * 512 + x) * 4..(y * 512 + x) * 4 + 3]
                        .try_into()
                        .unwrap()
                };
                let y = if detail { 116 } else { 39 };
                assert_eq!(
                    pixel(52, y),
                    if det_visible {
                        [255, 0, 0]
                    } else if gt_visible {
                        [0, 255, 255]
                    } else {
                        [255; 3]
                    }
                );
                if det_visible {
                    for row in y + 2..y + 14 {
                        for column in 55..100 {
                            assert_eq!(pixel(column, row), [255, 0, 0]);
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn explore_captions_keep_the_original_single_render_layer() {
        let explore =
            std::sync::Arc::new(crate::generated::fixture_exploreimagemetadata().unwrap());
        for visible in [false, true] {
            let layers = Source::Gallery(
                std::sync::Arc::new(GalleryContent::new(explore.clone())),
                visible,
            )
            .caption_layers();
            assert!(
                matches!(&layers[0], Source::Gallery(value, labels) if std::sync::Arc::ptr_eq(&value.metadata, &explore) && *labels == visible)
            );
            assert!(matches!(&layers[1], Source::Hidden));
            let layers = Source::Detail(
                super::super::DetailContent::new(explore.clone(), None),
                visible,
            )
            .caption_layers();
            assert!(
                matches!(&layers[0], Source::Detail(value, labels) if std::sync::Arc::ptr_eq(&value.explore, &explore) && *labels == visible)
            );
            assert!(matches!(&layers[1], Source::Hidden));
        }
    }

    #[test]
    fn explore_prepared_captions_follow_the_exact_paired_scene_and_unicode_width() {
        use std::sync::Arc;
        let (_model, _) = crate::view_model::test_support::explore_presentation();
        let mut native = crate::view_model::test_support::offered_explore();
        native.scene.categories = vec![crate::generated::ClassName {
            value: "source".into(),
        }];
        native.scene.palette = vec![crate::generated::AnnotationColor {
            hue: 120.0,
            saturation: 0.7,
            value: 0.8,
        }];
        native.scene.objects = vec![crate::view_model::test_support::annotation_object(0)];
        native.overlay.showlabels = true;
        native.overlay.classselection.mode = crate::generated::ExploreClassSelectionMode::All;
        native.dataset.classnames = vec![crate::generated::ClassName {
            value: "人é🙂".into(),
        }];
        native.dataset.palette = native.scene.palette.clone();
        native.labels = vec![crate::generated::ExploreLabel {
            box_: native.scene.objects[0].box_.clone(),
            category: 0,
            compiledindex: 0,
        }];
        let gallery = Arc::new(GalleryContent::new(Arc::new(native.clone())));
        assert_eq!(gallery.captions.get(0).unwrap().text, "人é🙂");
        assert_eq!(gallery.captions.get(0).unwrap().width, 30.5);
        assert_eq!(CachedLabel::new(String::new(), Color::BLACK).width, 20.0);
        for _ in 0..3 {
            Source::Gallery(gallery.clone(), true).visit(
                |category, _, name, color, _, _, cached| {
                    assert_eq!((category, name), (0, "人é🙂"));
                    assert_eq!(color, &native.dataset.palette[0]);
                    let expected = class_color(color);
                    assert_eq!(
                        [
                            cached.background.r,
                            cached.background.g,
                            cached.background.b
                        ]
                        .map(f32::to_bits),
                        [expected.r, expected.g, expected.b].map(f32::to_bits)
                    );
                    assert!(std::ptr::eq(cached, gallery.captions.get(0).unwrap()));
                    assert_eq!(
                        cached.paragraph.compare(label_text((), 30.5)),
                        text::Difference::None
                    );
                },
            );
        }
        let native = Arc::new(native);
        let original = super::super::DetailContent::new(native.clone(), None);
        let mut derived = crate::generated::UpscaleImageMetadata {
            kernel: crate::generated::UpscaleKernel::Default,
            preparedextent: native.frame.extent.clone(),
            preparedcontent: native.frame.content.clone(),
            input: native.frame.clone(),
            frame: native.frame.clone(),
            scene: native.scene.clone(),
        };
        derived.frame.source.kind = crate::generated::PresentationSourceKind::Upscale;
        derived.frame.extent = native
            .frame
            .extent
            .checked_scale(crate::generated::UpscaleImageMetadata::OUTPUT_SCALE)
            .unwrap();
        derived.frame.content = native
            .frame
            .content
            .checked_scale(crate::generated::UpscaleImageMetadata::OUTPUT_SCALE)
            .unwrap();
        derived.scene.categories.push(crate::generated::ClassName {
            value: "人é🙂".into(),
        });
        derived
            .scene
            .palette
            .push(crate::generated::AnnotationColor {
                hue: 240.0,
                saturation: 1.0,
                value: 1.0,
            });
        derived.scene.objects[0].category = 1;
        derived.scene.objects[0].box_.first.x = 123.0;
        let derived = Arc::new(derived);
        let prepared = super::super::DetailContent::new(native.clone(), Some(derived.clone()));
        assert_eq!(prepared.labels.len(), 1);
        assert!(prepared.labels.get(0).is_none());
        assert!(std::ptr::eq(prepared.scene(), &derived.scene));
        assert!(std::ptr::eq(prepared.overlay(), &native.overlay));
        assert!(Arc::ptr_eq(&prepared.clone().labels, &prepared.labels));
        for _ in 0..3 {
            let mut count = 0;
            Source::Detail(prepared.clone(), true).visit(
                |category, bounds, name, color, categories, overlay, cached| {
                    count += 1;
                    assert_eq!((category, categories, name), (1, 2, "人é🙂"));
                    assert_eq!(bounds.first.x, 123.0);
                    assert_eq!(color, &derived.scene.palette[1]);
                    assert!(std::ptr::eq(overlay.unwrap(), &native.overlay));

                    assert!(std::ptr::eq(cached, prepared.labels.get(1).unwrap()));
                    assert_eq!(cached.width, 30.5);
                    assert_eq!(
                        cached.paragraph.compare(label_text((), cached.width)),
                        text::Difference::None
                    );
                },
            );
            assert_eq!(count, 1);
        }
        // The same input frame does not give its source catalog authority over
        // the separately paired derived scene.
        assert_eq!(original.input_frame(), prepared.input_frame());
        Source::Detail(original, true).visit(|category, _, name, _, _, _, cached| {
            assert_eq!((category, name), (0, "source"));
            assert_eq!(cached.width, 53.0);
        });
        let mut filtered = (*native).clone();
        filtered.overlay.classselection.mode = crate::generated::ExploreClassSelectionMode::Subset;
        filtered.overlay.classselection.classes = vec![0];
        let hidden = super::super::DetailContent::new(Arc::new(filtered), Some(derived));
        Source::Detail(hidden, true)
            .visit(|_, _, _, _, _, _, _| panic!("paired source filter excludes derived category"));
    }

    #[test]
    fn explore_prepares_only_referenced_categories_and_preserves_visit_order() {
        use crate::generated::*;
        use std::sync::Arc;
        let mut native = crate::generated::fixture_exploreimagemetadata().unwrap();
        native.dataset.classnames = (0..256)
            .map(|category| ClassName {
                value: format!("class {category}"),
            })
            .collect();
        native.dataset.classnames[253].value = "人é🙂".into();
        native.dataset.classnames[7].value.clear();
        // Category 255 has a valid name but no palette entry.
        native.dataset.palette = (0..255)
            .map(|category| AnnotationColor {
                hue: category as f32,
                saturation: 0.7,
                value: 0.8,
            })
            .collect();
        native.scene.categories = native.dataset.classnames.clone();
        native.scene.palette = native.dataset.palette.clone();
        native.labels.clear();
        native.scene.objects.clear();
        native.overlay.classselection.mode = ExploreClassSelectionMode::All;
        let empty = Arc::new(native.clone());
        assert_eq!(GalleryContent::new(empty.clone()).captions.len(), 0);
        assert_eq!(
            super::super::DetailContent::new(empty, None).labels.len(),
            0
        );

        for (position, category) in [253, 7, 253, 255, 256, u16::MAX].into_iter().enumerate() {
            let mut object = crate::view_model::test_support::annotation_object(category);
            object.box_.first.x = position as f32;
            native.labels.push(ExploreLabel {
                box_: object.box_.clone(),
                category,
                compiledindex: 0,
            });
            native.scene.objects.push(object);
        }
        let gallery = Arc::new(GalleryContent::new(Arc::new(native.clone())));
        let detail = super::super::DetailContent::new(Arc::new(native.clone()), None);
        for captions in [&gallery.captions, detail.labels.as_ref()] {
            assert_eq!(captions.len(), 3);
            assert_eq!(captions.indices.len(), 256);
            assert!(captions.get(0).is_none());
            assert!(captions.get(256).is_none());
            assert!(captions.get(usize::from(u16::MAX)).is_none());
            assert_eq!(captions.get(255).unwrap().text, "class 255");
        }
        for visible in [true, false, true, true] {
            for (source, captions) in [
                (Source::Gallery(gallery.clone(), visible), &gallery.captions),
                (
                    Source::Detail(detail.clone(), visible),
                    detail.labels.as_ref(),
                ),
            ] {
                let mut seen = Vec::new();
                source.visit(|category, bounds, name, color, count, overlay, cached| {
                    seen.push((category, bounds.first.x, name.to_owned()));
                    assert_eq!(count, 256);
                    assert_eq!(color, &native.dataset.palette[usize::from(category)]);
                    assert_eq!(overlay.unwrap(), &native.overlay);
                    assert!(std::ptr::eq(
                        cached,
                        captions.get(usize::from(category)).unwrap()
                    ));
                    assert_eq!(cached.width, if category == 7 { 20.0 } else { 30.5 });
                    assert_eq!(
                        cached.paragraph.compare(label_text((), cached.width)),
                        text::Difference::None
                    );
                });
                assert_eq!(
                    seen,
                    if visible {
                        vec![
                            (253, 0.0, "人é🙂".into()),
                            (7, 1.0, "".into()),
                            (253, 2.0, "人é🙂".into()),
                        ]
                    } else {
                        Vec::new()
                    }
                );
                assert_eq!(captions.len(), 3);
            }
        }

        // Reusing every numeric identity cannot reuse a previous product's text.
        let mut replacement = native.clone();
        replacement.dataset.classnames[253].value = "replacement".into();
        replacement.scene.categories[253].value = "detail replacement".into();
        let replacement = Arc::new(replacement);
        let next_gallery = GalleryContent::new(replacement.clone());
        let next_detail = super::super::DetailContent::new(replacement, None);
        assert_eq!(next_gallery.captions.get(253).unwrap().text, "replacement");
        assert_eq!(
            next_detail.labels.get(253).unwrap().text,
            "detail replacement"
        );
        assert_eq!(gallery.captions.get(253).unwrap().text, "人é🙂");
        assert_eq!(detail.labels.get(253).unwrap().text, "人é🙂");
        assert!(!Arc::ptr_eq(&detail.labels, &next_detail.labels));

        native.overlay.classselection.mode = ExploreClassSelectionMode::Subset;
        native.overlay.classselection.classes = vec![253, u32::MAX, 253, 256];
        native.scene.objects[0].enabled = false;
        let filtered = super::super::DetailContent::new(Arc::new(native), None);
        // Selection is prepared once; object enablement still applies in source order.
        assert_eq!(filtered.labels.len(), 1);
        let mut seen = Vec::new();
        Source::Detail(filtered, true).visit(|category, bounds, _, _, _, _, _| {
            seen.push((category, bounds.first.x));
        });
        assert_eq!(seen, vec![(253, 2.0)]);
    }

    #[test]
    fn prediction_labels_cache_exact_text_and_keep_source_products_distinct() {
        let _model = crate::view_model::test_support::bootstrapped();
        let mut snapshot = crate::generated::fixture_predictimagemetadata().unwrap();
        snapshot.frame.extent.width = 4112;
        snapshot.frame.extent.height = 32;
        snapshot.frame.content.width = 4112;
        snapshot.frame.content.height = 32;
        snapshot.labels = (0..4096)
            .map(|index| crate::generated::VisualObjectLabel {
                box_: crate::generated::AnnotationBox {
                    first: crate::generated::AnnotationPoint {
                        x: index as f32,
                        y: 2.0,
                    },
                    second: crate::generated::AnnotationPoint {
                        x: index as f32 + 10.0,
                        y: 12.0,
                    },
                },
                classreference: if index == 0 { 0 } else { 79 },
                classdomain: if index == 0 {
                    crate::generated::ClassReferenceDomain::Foreground
                } else {
                    crate::generated::ClassReferenceDomain::RawOutputSlot
                },
                confidence: 0.75,
                authored: false,
                color: crate::generated::AnnotationColor {
                    hue: 120.0,
                    saturation: 1.0,
                    value: 0.8,
                },
                skeleton: crate::generated::VisualSkeleton {
                    schema: crate::generated::ClassKeypointSchema {
                        names: Vec::new(),
                        skeleton: Vec::new(),
                        horizontalflip: Vec::new(),
                        okssigmas: Vec::new(),
                    },
                    joints: Vec::new(),
                },
                name: if index == 0 {
                    "person".into()
                } else {
                    String::new()
                },
            })
            .collect();
        let retained = Arc::new(PredictionContent::new(snapshot.clone()));
        let canvas = Rectangle::with_size(Size::new(4112.0, 32.0));
        let view = caption_view(canvas, [0, 0, 4112, 32]);
        let mut layout = CaptionLayout::default();
        let pointer = retained.labels[0].caption.text.as_ptr();
        let paragraph = retained.labels[0].caption.paragraph.clone();
        for _ in 0..3 {
            layout.prepare(&retained, view);
            assert_eq!(layout.preparations, 1);
            assert_eq!(layout.visible.len(), 4096);
            for (index, (label_index, placement)) in layout.visible.iter().enumerate() {
                let label = &retained.labels[*label_index];
                assert_eq!(label.object_index, index);
                assert_eq!(
                    placement.background.position(),
                    Point::new(index as f32, 2.0)
                );
                assert_eq!(label.caption.background, Color::from_rgb(0.0, 0.8, 0.0));
                assert_eq!(label.caption.foreground, Color::BLACK);
                if index == 0 {
                    assert_eq!(label.caption.text, "person 0.75");
                    assert_eq!(label.caption.text.as_ptr(), pointer);
                    assert!(std::ptr::eq(
                        label.caption.paragraph.buffer(),
                        paragraph.buffer()
                    ));
                } else {
                    assert_eq!(label.caption.text, "Raw slot 79 0.75");
                }
            }
        }
        snapshot.contentidentity += 1;
        snapshot.labels[0].name = "changed".into();
        let replacement = Arc::new(PredictionContent::new(snapshot.clone()));
        layout.prepare(&replacement, view);
        assert_eq!(layout.preparations, 2);
        assert_eq!(
            replacement.labels[layout.visible[0].0].caption.text,
            "changed 0.75"
        );
        assert_eq!(retained.labels[0].caption.text, "person 0.75");
        assert_eq!(replacement.frame().source, retained.frame().source);
        assert_ne!(replacement.identity(), retained.identity());
    }

    #[test]
    fn prediction_captions_use_paired_policy_original_indices_and_derived_bounds() {
        use crate::generated::*;
        let model = crate::view_model::test_support::bootstrapped();
        let mut snapshot = crate::generated::fixture_predictimagemetadata().unwrap();
        snapshot.frame.extent.width = 64;
        snapshot.frame.extent.height = 64;
        snapshot.frame.content.width = 64;
        snapshot.frame.content.height = 64;
        snapshot.preview.labels = true;
        snapshot.preview.confidencethreshold = 0.5;
        snapshot.labels = [0.49, 0.5, 1.0]
            .into_iter()
            .enumerate()
            .map(|(index, confidence)| prediction_label(index, confidence))
            .collect();
        let paired = PredictionContent::new(snapshot.clone());
        assert_eq!(paired.objects(), snapshot.labels);
        let mut layout = CaptionLayout::default();
        let canvas = Rectangle::with_size(Size::new(64.0, 64.0));
        for (labels, threshold, expected) in [
            (true, 0.5, vec![1, 2]),
            (false, 1.0, vec![]),
            (true, 1.0, vec![2]),
            (true, 0.0, vec![0, 1, 2]),
        ] {
            snapshot.preview.labels = labels;
            snapshot.preview.confidencethreshold = threshold;
            let content = Arc::new(PredictionContent::new(snapshot.clone()));
            layout.prepare(&content, caption_view(canvas, [0, 0, 64, 64]));
            let indices: Vec<_> = layout
                .visible
                .iter()
                .map(|(index, _)| content.labels[*index].object_index)
                .collect();
            assert_eq!(indices, expected);
            assert_eq!(content.objects(), snapshot.labels);
        }
        // Upscale retains the policy of its paired input through later snapshot edits.
        let mut derived = UpscaleImageMetadata {
            kernel: crate::generated::UpscaleKernel::Default,
            preparedextent: paired.frame().extent.clone(),
            preparedcontent: paired.frame().content.clone(),
            input: paired.frame().clone(),
            frame: paired.frame().clone(),
            scene: model.annotation.snapshot.unwrap().ui.scene,
        };
        derived.frame.source.kind = PresentationSourceKind::Upscale;
        let factor = UpscaleImageMetadata::OUTPUT_SCALE;
        derived.preparedextent.width = 96;
        derived.preparedcontent.width = 96;
        derived.frame.extent = derived.preparedextent.checked_scale(factor).unwrap();
        derived.frame.content = derived.preparedcontent.checked_scale(factor).unwrap();
        let derived = Arc::new(paired.with_upscale(Arc::new(derived)));
        assert_eq!(derived.objects(), snapshot.labels);
        let canvas = Rectangle::new(Point::new(7.0, 11.0), Size::new(144.0, 64.0));
        let crop = [3 * factor, factor, 48 * factor, 32 * factor];
        layout.prepare(&derived, caption_view(canvas, crop));
        assert_eq!(layout.visible.len(), 2);
        let expected = [
            (1, "object-1 0.5", Color::from_rgb8(255, 255, 0), 43.0, 98.0),
            (2, "object-2 1", Color::from_rgb8(0, 255, 0), 88.0, 83.0),
        ];
        for ((label_index, placed), (index, text, color, x, width)) in
            layout.visible.iter().zip(expected)
        {
            let label = &derived.labels[*label_index];
            assert_eq!(label.object_index, index);
            assert_eq!(derived.objects()[index].classreference, index as i32);
            assert_eq!(label.caption.text, text);
            assert_eq!(label.caption.background, color);
            assert_eq!(label.caption.foreground, Color::BLACK);
            assert_eq!(
                placed.background,
                Rectangle::new(Point::new(x, 13.0), Size::new(width, 19.0))
            );
            assert_eq!(placed.position, Point::new(x + 3.0, 22.5));
            assert_eq!(placed.glyph_clip, canvas);
        }
    }

    #[test]
    fn labelled_workspace_retains_the_actual_shader_pan_zoom_and_fps_state() {
        use iced::advanced::renderer::Headless;
        super::super::reset_test_releases();
        let (_model, frame) = crate::view_model::test_support::explore_presentation();
        let snapshot = &mut crate::view_model::test_support::offered_explore();
        snapshot.scene.categories = vec![crate::generated::ClassName {
            value: "person".into(),
        }];
        snapshot.scene.palette = vec![crate::generated::AnnotationColor {
            hue: 120.0,
            saturation: 1.0,
            value: 0.8,
        }];
        snapshot.overlay.showlabels = true;
        snapshot.overlay.classselection.mode = crate::generated::ExploreClassSelectionMode::All;
        snapshot.scene.objects = [(100.0, 100.0), (30.0, 45.0)]
            .into_iter()
            .map(|(x, y)| {
                let mut object = crate::view_model::test_support::annotation_object(0);
                object.box_.first = crate::generated::AnnotationPoint { x, y };
                object.box_.second = crate::generated::AnnotationPoint {
                    x: x + 30.0,
                    y: y + 30.0,
                };
                object
            })
            .collect();
        super::super::metadata::install_explore(frame, snapshot);
        assert!(super::super::accept_publication(frame));
        super::super::authorize_draw(Some(frame));
        super::super::complete_sample(frame);
        let surface = crate::view_model::test_support::physical_surface(frame);
        let source = Source::Detail(
            super::super::DetailContent::new(std::sync::Arc::new(snapshot.clone()), None),
            true,
        );
        let program = |show_fps| Program::<()> {
            live_capture: None,
            show_fps,
            input: None,
            local: None,
            publish: None,
            surface,
            placement: super::super::Placement::Contain,
            role: crate::presentation_surface::Role::Viewer,
            control_id: crate::view::workspace::STABLE_ID,
        };
        let _renderer_cleanup = super::super::TestRendererCleanup;
        let mut renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("label-wrapper acceptance requires the container GPU backend");
        let mut element = view(program(true), source.clone(), false);
        let mut tree = widget::Tree::new(&element);
        tree.diff(element.as_widget_mut());
        let bounds = Rectangle::new(Point::new(10.0, 20.0), Size::new(640.0, 480.0));
        let node = element
            .as_widget_mut()
            .layout(
                &mut tree,
                &renderer,
                &layout::Limits::new(bounds.size(), bounds.size()),
            )
            .move_to(bounds.position());
        let now = iced::time::Instant::now();
        let deliver = |element: &mut Element<'_, ()>,
                       tree: &mut widget::Tree,
                       renderer: &iced::Renderer,
                       event: Event,
                       cursor| {
            let mut messages = Vec::new();
            let mut shell = Shell::new(
                &iced::window::Headless,
                iced_runtime::core::shell::Waker::new(|| {}),
                &mut messages,
            );
            element.as_widget_mut().update(
                tree,
                &event,
                Layout::new(&node),
                cursor,
                renderer,
                &mut shell,
                &bounds,
            );
            shell.redraw_request()
        };
        let first_redraw = deliver(
            &mut element,
            &mut tree,
            &renderer,
            Event::Window(iced::window::Event::RedrawRequested(now)),
            mouse::Cursor::Unavailable,
        );
        assert_eq!(first_redraw, iced::window::RedrawRequest::NextFrame);
        let cursor = mouse::Cursor::Available(Point::new(200.0, 150.0));
        deliver(
            &mut element,
            &mut tree,
            &renderer,
            Event::Keyboard(iced::keyboard::Event::ModifiersChanged(
                iced::keyboard::Modifiers::CTRL,
            )),
            cursor,
        );
        let zoom = deliver(
            &mut element,
            &mut tree,
            &renderer,
            Event::Mouse(mouse::Event::WheelScrolled {
                delta: mouse::ScrollDelta::Lines { x: 0.0, y: 2.0 },
            }),
            cursor,
        );
        assert_eq!(zoom, iced::window::RedrawRequest::NextFrame);
        deliver(
            &mut element,
            &mut tree,
            &renderer,
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Right)),
            cursor,
        );
        let pan = deliver(
            &mut element,
            &mut tree,
            &renderer,
            Event::Mouse(mouse::Event::CursorMoved {
                position: Point::new(220.0, 160.0),
            }),
            mouse::Cursor::Available(Point::new(220.0, 160.0)),
        );
        assert_eq!(pan, iced::window::RedrawRequest::NextFrame);
        let render =
            |element: &Element<'_, ()>, tree: &widget::Tree, renderer: &mut iced::Renderer| {
                let extent = iced::Size::new(680, 540);
                renderer.reset(Rectangle::with_size(iced::Size::new(680.0, 540.0)));
                element.as_widget().draw(
                    tree,
                    renderer,
                    &crate::fluent_theme::app_theme(false),
                    &renderer::Style::default(),
                    Layout::new(&node),
                    mouse::Cursor::Unavailable,
                    &bounds,
                );
                renderer.screenshot(
                    &iced::widget::shader::Viewport::with_physical_size(extent, 1.0),
                    Color::WHITE,
                )
            };
        let before = render(&element, &tree, &mut renderer);
        let pixel = |image: &[u8], x: usize, y: usize| -> [u8; 3] {
            image[(y * 680 + x) * 4..(y * 680 + x) * 4 + 3]
                .try_into()
                .unwrap()
        };
        let green = |color: [u8; 3]| color[0] < 10 && color[1] > 150 && color[2] < 10;
        // Expected transformed positions come from the physical wheel/pan
        // gestures, and are observed in actual Labelled::draw GPU output.
        assert!(green(pixel(&before, 79, 98)));
        assert!(green(pixel(&before, 11, 30)));
        assert_eq!(pixel(&before, 5, 30), [255; 3]); // The second label is clipped.
        assert_eq!(pixel(&before, 111, 122), [0; 3]); // Its original position moved.
        assert_eq!(pixel(&before, 572, 28), [255; 3]); // Enabled FPS background.
        let glyph_pixels = (29..45)
            .flat_map(|y| (580..632).map(move |x| (x, y)))
            .filter(|&(x, y)| {
                pixel(&before, x, y)
                    .into_iter()
                    .all(|channel| channel < 160)
            })
            .count();
        assert!(
            glyph_pixels >= 12,
            "FPS glyphs must occupy the counter interior"
        );
        let mut replacement = view(program(false), source, false);
        tree.diff(replacement.as_widget_mut());
        let settled = deliver(
            &mut replacement,
            &mut tree,
            &renderer,
            Event::Window(iced::window::Event::RedrawRequested(now)),
            cursor,
        );
        assert_eq!(settled, iced::window::RedrawRequest::Wait);
        let after = render(&replacement, &tree, &mut renderer);
        assert_eq!(pixel(&after, 79, 98), pixel(&before, 79, 98));
        assert_eq!(pixel(&after, 11, 30), pixel(&before, 11, 30));
        assert_eq!(pixel(&after, 572, 28), [0; 3]);
    }

    #[test]
    fn gallery_labels_share_source_scale_and_clip_with_images_and_hits() {
        let bounds = Rectangle {
            x: 15.0,
            y: -37.25,
            width: 600.0,
            height: 450.0,
        };
        let geometry = placement_geometry(
            bounds,
            (400, 400),
            super::super::Placement::GalleryGrid {
                first_row: 0,
                columns: 4,
                rows: 4,
                row_capacity: 4,
                row_origin: 0,
            },
            super::super::ViewTransform::FIT,
        )
        .unwrap();
        let projection = CaptionProjection {
            geometry,
            region: [0, 0, 400, 400],
            input_scale: [1.0; 2],
        };
        let mut anchor = crate::generated::AnnotationPoint { x: 100.0, y: 100.0 };
        let label = projection.label_bounds(&anchor, 53.0);
        assert_eq!(label.x, 165.0);
        assert_eq!(label.y, 112.75);
        assert_eq!(
            super::super::inverse_content_point(geometry, Point::new(label.x, label.y), (400, 400)),
            Some((100.0, 100.0))
        );
        let clip = Rectangle {
            x: 15.0,
            y: 0.0,
            width: 600.0,
            height: 450.0,
        };
        assert!(label.intersection(&clip).is_some());
        anchor.y = 0.0;
        assert!(
            projection
                .label_bounds(&anchor, 53.0)
                .intersection(&clip)
                .is_none()
        );
        anchor.y = 330.0;
        assert!(
            projection
                .label_bounds(&anchor, 53.0)
                .intersection(&clip)
                .is_none()
        );
    }

    #[test]
    fn detail_uses_its_own_catalog_geometry_and_visibility_without_gallery_labels() {
        let mut snapshot = crate::generated::fixture_exploreimagemetadata().unwrap();
        snapshot.scene.categories = vec![crate::generated::ClassName {
            value: "人".into()
        }];
        snapshot.scene.palette = vec![crate::generated::AnnotationColor {
            hue: 120.0,
            saturation: 0.7,
            value: 0.8,
        }];
        snapshot.scene.objects = vec![crate::view_model::test_support::annotation_object(0)];
        snapshot.overlay.showboxes = false;
        snapshot.overlay.showlabels = true;
        assert!(snapshot.labels.is_empty());
        let collect = |source: Source| {
            let mut labels = Vec::new();
            source.visit(|category, bounds, name, color, count, _, _| {
                labels.push((
                    category,
                    bounds.clone(),
                    name.to_owned(),
                    color.clone(),
                    count,
                ))
            });
            labels
        };
        let detail = |scene: &crate::generated::AnnotationSceneContent,
                      overlay: &crate::generated::ExploreOverlay| {
            let mut snapshot = crate::generated::fixture_exploreimagemetadata().unwrap();
            snapshot.scene = scene.clone();
            snapshot.overlay = overlay.clone();
            Source::Detail(
                super::super::DetailContent::new(std::sync::Arc::new(snapshot.clone()), None),
                overlay.showlabels,
            )
        };
        assert!(
            collect(Source::Gallery(
                std::sync::Arc::new(GalleryContent::new(std::sync::Arc::new(snapshot.clone()))),
                snapshot.overlay.showlabels
            ))
            .is_empty()
        );
        let labels = collect(detail(&snapshot.scene, &snapshot.overlay));
        assert_eq!(labels.len(), 1);
        assert_eq!(labels[0].2, "人");
        assert_eq!(labels[0].3, snapshot.scene.palette[0]);
        let mut upscale_scene = snapshot.scene.clone();
        upscale_scene.objects[0].box_.first.x = 123.0;
        assert_eq!(
            collect(detail(&upscale_scene, &snapshot.overlay))[0]
                .1
                .first
                .x,
            123.0
        );
        snapshot.overlay.classselection.mode = crate::generated::ExploreClassSelectionMode::None;
        assert!(collect(detail(&snapshot.scene, &snapshot.overlay)).is_empty());
        snapshot.overlay.classselection.mode = crate::generated::ExploreClassSelectionMode::Subset;
        snapshot.overlay.classselection.classes = vec![0];
        assert_eq!(collect(detail(&snapshot.scene, &snapshot.overlay)).len(), 1);
        snapshot.scene.objects[0].enabled = false;
        assert!(collect(detail(&snapshot.scene, &snapshot.overlay)).is_empty());
    }
}
