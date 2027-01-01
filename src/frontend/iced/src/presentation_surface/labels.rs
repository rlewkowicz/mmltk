use super::{
    PlacementGeometry, Program, Surface, WorkspaceViewport,
    gallery::{Sheet, paired_labels},
    placement_geometry,
};
use crate::decoration::{Decoration, Frame, Input};
use crate::fluent_theme::{Element, Theme};
use crate::generated::ValidationImageMetadata;
use iced::advanced::Renderer as _;
#[cfg(test)]
use iced::advanced::layout;
use iced::advanced::text::{Paragraph as _, Renderer as _};
use iced::advanced::{Layout, Shell, renderer, text, widget};
use iced::{Color, Event, Fill, Point, Rectangle, Size, mouse};
use std::cell::RefCell;
use std::sync::Arc;

#[cfg(test)]
thread_local! {
    // Count only this widget's own scheduling decision during composed-page tests.
    pub(crate) static SELF_REQUESTS: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
}

/// Maps annotation coordinates from an input image into its displayed crop.
#[derive(Clone, Copy)]
struct CaptionProjection {
    /// Placed image rectangle in display coordinates.
    geometry: PlacementGeometry,
    /// Sampled output rectangle given as pixel origin and dimensions.
    region: [u32; 4],
    /// Horizontal and vertical ratios from input pixels to output pixels.
    input_scale: [f32; 2],
}

impl CaptionProjection {
    /// Scale an input point and project it relative to the sampled crop.
    fn point(self, x: f32, y: f32) -> Point {
        let [left, top, width, height] = self.region;
        let x = x * self.input_scale[0] - left as f32;
        let y = y * self.input_scale[1] - top as f32;
        Point::new(
            self.geometry.x + x * self.geometry.width / width as f32,
            self.geometry.y + y * self.geometry.height / height as f32,
        )
    }

    /// Place a fixed-height caption box at a projected annotation anchor.
    fn label_bounds(self, anchor: &crate::generated::AnnotationPoint, width: f32) -> Rectangle {
        Rectangle::new(self.point(anchor.x, anchor.y), Size::new(width, 19.0))
    }

    /// Map an integer pixel rectangle into display coordinates.
    fn bounds(self, [x, y, width, height]: [u32; 4]) -> Rectangle {
        self.rectangle(Rectangle {
            x: x as f32,
            y: y as f32,
            width: width as f32,
            height: height as f32,
        })
    }

    /// Project a floating-point area using the same transform as its anchor.
    fn rectangle(self, area: Rectangle) -> Rectangle {
        Rectangle::new(
            self.point(area.x, area.y),
            Size::new(
                area.width * self.input_scale[0] * self.geometry.width / self.region[2] as f32,
                area.height * self.input_scale[1] * self.geometry.height / self.region[3] as f32,
            ),
        )
    }

    /// Convert a native visual region to its displayed rectangle.
    fn region_bounds(self, region: &crate::generated::VisualRegion) -> Rectangle {
        self.bounds([region.x, region.y, region.width, region.height])
    }
}

/// Gallery publication paired with the captions needed for its visible tiles.
pub(crate) struct GalleryContent {
    /// Shared dataset, atlas layout, order and labels for this publication.
    pub(crate) metadata: std::sync::Arc<crate::generated::ExploreImageMetadata>,
    /// Shaped category names for labels referenced by the displayed atlas.
    captions: CategoryCaptions,
    /// Number of matched labels per visible logical slot.
    label_counts: Vec<u32>,
    /// Lazily initialized card text skipped when the grid is too dense for captions.
    cards: std::sync::OnceLock<Vec<CardCaption>>,
}

/// Shaped text for a tile's identity and loading or label status.
struct CardCaption {
    /// Paragraph identifying the compiled image index.
    identity: iced::advanced::graphics::text::Paragraph,
    /// Paragraph distinguishing a pending tile from its available label count.
    summary: iced::advanced::graphics::text::Paragraph,
}

impl GalleryContent {
    /// Index paired labels and prepare only the category names they reference.
    pub(crate) fn new(metadata: std::sync::Arc<crate::generated::ExploreImageMetadata>) -> Self {
        let mut label_counts = vec![0; metadata.order.visibleindices.len()];
        let captions = CategoryCaptions::new(
            &metadata.dataset.classnames,
            &metadata.dataset.palette,
            paired_labels(&metadata).flatten().map(|(slot, label)| {
                label_counts[slot as usize] += 1;
                label.category
            }),
        );
        Self {
            metadata,
            captions,
            label_counts,
            cards: Default::default(),
        }
    }

    /// Report whether the current filter matches no images.
    pub(crate) fn is_empty(&self) -> bool {
        self.metadata.order.matchingcount == 0
    }

    /// Shape each card's index and summary once per publication on first use. Skip dense grids and
    /// distinguish pending counts from confirmed zeroes.
    fn card_captions(&self) -> &[CardCaption] {
        self.cards.get_or_init(|| {
            let order = &self.metadata.order.visibleindices;
            let paragraph = |s: &str| {
                iced::advanced::graphics::text::Paragraph::with_text(label_text(s, 148.0))
            };
            order
                .iter()
                .zip(&self.metadata.gallery.slots)
                .zip(&self.label_counts)
                .map(|((&index, &ready), &count)| {
                    let summary = match (ready, count) {
                        (false, _) => paragraph("Loading…"),
                        (true, 1) => paragraph("1 label"),
                        (true, n) => paragraph(&format!("{n} labels")),
                    };
                    CardCaption {
                        identity: paragraph(&format!("#{index}")),
                        summary,
                    }
                })
                .collect()
        })
    }

    /// Resolve the displayed grid and identify the preview under the clipped cursor.
    fn sheet_and_hover(
        &self,
        placement: super::Placement,
        geometry: PlacementGeometry,
        clip: Rectangle,
        cursor: mouse::Cursor,
    ) -> (Sheet, Option<u32>) {
        let sheet = Sheet::displayed(geometry, &self.metadata, placement, 1.0);
        let hover = cursor
            .position_over(clip)
            .and_then(|point| sheet.hit(point, self.metadata.order.visibleindices.len()));
        (sheet, hover)
    }

    /// Draw visible card decoration and captions in the same grid as the sampled previews.
    fn draw_cards(
        &self,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        sheet: Sheet,
        clip: Rectangle,
        hover: Option<u32>,
        selected: Option<u32>,
    ) {
        let indices = &self.metadata.order.visibleindices;
        let tokens = theme.tokens();
        if sheet.caption > 0.0 {
            for (slot, text) in self.card_captions().iter().enumerate() {
                let card = sheet.card(slot as u32);
                let Some(band) = clip.intersection(&Rectangle {
                    y: card.y + card.height - sheet.caption,
                    height: sheet.caption,
                    ..card
                }) else {
                    continue;
                };
                let y = card.y + card.height - sheet.caption * 0.5;
                renderer.fill_paragraph(
                    &text.identity,
                    Point::new(card.x + 8.0, y),
                    tokens.neutral_foreground1,
                    band,
                );
                let x = card.x + card.width - 8.0 - text.summary.min_bounds().width;
                if x >= card.x + 16.0 + text.identity.min_bounds().width {
                    renderer.fill_paragraph(
                        &text.summary,
                        Point::new(x, y),
                        tokens.neutral_foreground2,
                        band,
                    );
                }
            }
        }
        let selection = sheet.feature.map(|(slot, _)| slot).or_else(|| {
            selected
                .and_then(|image| indices.iter().position(|index| *index == image))
                .map(|slot| slot as u32)
        });
        for (slot, width, color) in [
            (
                hover.filter(|_| hover != selection),
                1.0,
                tokens.neutral_foreground2,
            ),
            (selection, 2.0, tokens.brand_foreground1),
        ] {
            if let Some(slot) = slot {
                renderer.fill_quad(
                    renderer::Quad {
                        bounds: sheet.card(slot),
                        border: iced::Border {
                            width,
                            color,
                            radius: sheet.radius().into(),
                        },
                        ..Default::default()
                    },
                    Color::TRANSPARENT,
                );
            }
        }
    }
}

/// Prepared object labels and source metadata for a prediction or Live image.
pub(crate) struct PredictionContent {
    /// Original prediction or Live publication supplying object positions.
    metadata: ObjectMetadata,
    /// Filtered captions indexed back into the original object list.
    labels: Vec<PredictionLabel>,
    /// Optional derived publication used to display a higher-resolution image.
    upscale: Option<std::sync::Arc<crate::generated::UpscaleImageMetadata>>,
    /// Pixel scale mapping input annotations onto the displayed output.
    input_scale: [f32; 2],
}
/// A shaped caption linked to one object in its original publication.
struct PredictionLabel {
    /// Index into the unfiltered native object list.
    object_index: usize,
    /// Prepared text and contrast colors for this object.
    caption: CachedLabel,
}
/// Distinguishes batch prediction metadata from a Live analysis publication.
enum ObjectMetadata {
    /// Batch output accompanied by its preview display policy.
    Prediction(
        /// Shared prediction image and object metadata.
        std::sync::Arc<crate::generated::PredictImageMetadata>,
    ),
    /// Capture result with its own analysis and geometry facts.
    Live(
        /// Shared Live image publication supplying the object list.
        std::sync::Arc<crate::generated::LiveImageMetadata>,
    ),
}
/// Reusable caption with shaped text, colors and optional cell constraints.
pub(crate) struct CachedLabel {
    /// Display copy retained alongside the shaped paragraph.
    text: String,
    /// Allocated caption width in logical pixels including padding.
    width: f32,
    /// Shaped glyphs reused across draws.
    paragraph: iced::advanced::graphics::text::Paragraph,
    /// Class color used behind the text.
    background: Color,
    /// Black or white text selected from the background brightness.
    foreground: Color,
    /// Optional pixel rectangle confining the caption to its image cell.
    cell: Option<[u32; 4]>,
}

/// Visible rectangles and text origin for one caption draw.
struct CaptionPlacement {
    /// Rectangle to paint behind the glyphs.
    background: Rectangle,
    /// Text origin including the caption inset.
    position: Point,
    /// Clip applied to shaped glyphs including any overhang.
    glyph_clip: Rectangle,
}

/// Compact caption cache indexed by the original category catalog. Shape only referenced names and
/// encode detail selection in the absent-index sentinel.
pub(super) struct CategoryCaptions {
    /// Catalog-to-cache lookup with an absent sentinel for unreferenced categories.
    indices: Vec<usize>,
    /// Shaped labels stored only for referenced catalog entries.
    captions: Vec<CachedLabel>,
}
impl CategoryCaptions {
    /// Cache each valid category once, using transparent fill when a palette entry is missing.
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

    /// Borrow a prepared caption or return none for missing or unreferenced categories.
    fn get(&self, category: usize) -> Option<&CachedLabel> {
        self.captions.get(*self.indices.get(category)?)
    }

    #[cfg(test)]
    pub(super) fn len(&self) -> usize {
        self.captions.len()
    }
}
/// Configure a single unwrapped line of advanced-shaped text within the padded width.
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
    /// Shape the supplied copy and choose contrasting text from the background luminance.
    pub(crate) fn new(text: String, background: Color) -> Self {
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

    /// Place a caption above the region while keeping its origin inside the clip.
    pub(crate) fn draw_above(
        &self,
        renderer: &mut iced::Renderer,
        region: Rectangle,
        clip: Rectangle,
    ) {
        let bounds = Rectangle {
            x: region.x.min(clip.x + clip.width - self.width).max(clip.x),
            y: (region.y - 19.0).max(clip.y),
            width: self.width,
            height: 19.0,
        };
        if let Some(placement) = self.place(bounds, clip, &[], true) {
            self.draw(renderer, &placement);
        }
    }

    /// Resolve a visible caption and reject footprints obstructed by excluded regions.
    fn place(
        &self,
        bounds: Rectangle,
        clip: Rectangle,
        exclusions: &[Rectangle],
        clip_background: bool,
    ) -> Option<CaptionPlacement> {
        let background = bounds.intersection(&clip)?;
        let glyph_clip = if exclusions.is_empty() {
            clip
        } else {
            unblocked_footprint(bounds, self.paragraph.min_bounds(), clip, exclusions)?
        };
        Some(CaptionPlacement {
            background: if clip_background { background } else { bounds },
            position: Point::new(bounds.x + 3.0, bounds.y + 9.5),
            glyph_clip,
        })
    }

    /// Paint a previously positioned background and clipped paragraph.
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
    /// Prepare object captions from a batch prediction and its preview policy.
    pub(crate) fn new(
        metadata: impl Into<std::sync::Arc<crate::generated::PredictImageMetadata>>,
    ) -> Self {
        Self::prepare(ObjectMetadata::Prediction(metadata.into()))
    }
    /// Prepare captions for the objects in a Live publication.
    pub(crate) fn from_live(metadata: std::sync::Arc<crate::generated::LiveImageMetadata>) -> Self {
        Self::prepare(ObjectMetadata::Live(metadata))
    }
    /// Apply batch label visibility and confidence filtering, exempting authored labels from the
    /// confidence test. Keep all supplied Live labels.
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
    /// Borrow the source object list independently of the displayed output resolution.
    pub(crate) fn objects(&self) -> &[crate::generated::VisualObjectLabel] {
        match &self.metadata {
            ObjectMetadata::Prediction(value) => &value.labels,
            ObjectMetadata::Live(value) => &value.labels,
        }
    }
    /// Borrow the batch preview policy when this is a prediction result.
    pub(crate) fn preview(&self) -> Option<&crate::generated::PredictionRunPreview> {
        match &self.metadata {
            ObjectMetadata::Prediction(value) => Some(&value.preview),
            ObjectMetadata::Live(_) => None,
        }
    }
    /// Return shared capture metadata only for a Live publication.
    pub(crate) fn live_metadata(
        &self,
    ) -> Option<&std::sync::Arc<crate::generated::LiveImageMetadata>> {
        match &self.metadata {
            ObjectMetadata::Live(value) => Some(value),
            ObjectMetadata::Prediction(_) => None,
        }
    }
    /// Build the input-to-display projection for the given image rectangle and crop.
    fn projection(&self, geometry: PlacementGeometry, region: [u32; 4]) -> CaptionProjection {
        CaptionProjection {
            geometry,
            region,
            input_scale: self.input_scale,
        }
    }
    /// Report Live analysis status, leaving batch predictions unspecified.
    pub(crate) fn analyzed(&self) -> Option<bool> {
        match &self.metadata {
            ObjectMetadata::Live(value) => Some(value.analyzed),
            _ => None,
        }
    }
    /// Borrow document facts from the input preceding any upscale.
    pub(super) fn input_document(&self) -> &crate::generated::VisualDocumentFacts {
        match &self.metadata {
            ObjectMetadata::Prediction(value) => &value.document,
            ObjectMetadata::Live(value) => &value.document,
        }
    }
    /// Return the original visual frame used for labels and viewer actions.
    pub(crate) fn input_frame(&self) -> &crate::generated::VisualFrame {
        match &self.metadata {
            ObjectMetadata::Prediction(value) => &value.frame,
            ObjectMetadata::Live(value) => &value.frame,
        }
    }
    /// Prefer the derived output frame when an upscale is attached.
    pub(crate) fn frame(&self) -> &crate::generated::VisualFrame {
        self.upscale
            .as_ref()
            .map_or_else(|| self.input_frame(), |value| &value.frame)
    }
    /// Pair source session with prediction content identity or Live frame revision.
    pub(crate) fn identity(&self) -> (u64, u64) {
        let frame = self.input_frame();
        (
            crate::generated::presentation_source_session(frame.source.kind),
            match &self.metadata {
                ObjectMetadata::Prediction(value) => value.contentidentity,
                ObjectMetadata::Live(value) => value.frame.revision,
            },
        )
    }
    /// Attach a derived output and recompute annotation scale from the original extent.
    pub(crate) fn with_upscale(
        mut self,
        upscale: std::sync::Arc<crate::generated::UpscaleImageMetadata>,
    ) -> Self {
        self.input_scale =
            super::geometry::output_scale(&self.input_frame().extent, &upscale.frame.extent);
        self.upscale = Some(upscale);
        self
    }
}

/// Prepared ground truth and prediction captions for a validation display.
pub(crate) struct ValidationContent {
    /// Shared sample selection, overlay controls and validation image geometry.
    pub(crate) metadata: std::sync::Arc<crate::generated::ValidationImageMetadata>,
    /// Caption sets for the independently visible validation layers.
    labels: [Vec<(usize, usize, crate::generated::AnnotationBox, CachedLabel)>; 2],
    /// Optional higher-resolution result derived from the validation image.
    pub(crate) upscale: Option<std::sync::Arc<crate::generated::UpscaleImageMetadata>>,
}
impl ValidationContent {
    /// Prepare labels for available displayed samples, filtering predictions at the confidence
    /// threshold.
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
                            let columns = ValidationImageMetadata::ATLAS_COLUMNS;
                            let width = metadata.frame.extent.width / columns;
                            let height =
                                metadata.frame.extent.height / ValidationImageMetadata::ATLAS_ROWS;
                            [
                                sample_index as u32 % columns * width,
                                sample_index as u32 / columns * height,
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
    /// Resolve the displayed validation frame including a selected upscale.
    pub(crate) fn frame(&self) -> &crate::generated::VisualFrame {
        self.upscale
            .as_ref()
            .map_or(&self.metadata.frame, |value| &value.frame)
    }
    /// Rescale label coordinates and clipping cells to the enlarged frame before attaching the
    /// validation upscale.
    pub(crate) fn with_upscale(
        mut self,
        upscale: std::sync::Arc<crate::generated::UpscaleImageMetadata>,
    ) -> Self {
        let [scale_x, scale_y] =
            super::geometry::output_scale(&self.metadata.frame.extent, &upscale.frame.extent);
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

/// Per-widget selection of overlay content and interaction affordances.
#[derive(Clone)]
pub(crate) enum Source {
    /// Display an Explore gallery with optional object captions and selection.
    Gallery(
        /// Published gallery and its lazily prepared card text.
        std::sync::Arc<GalleryContent>,
        /// Whether object labels should be drawn over gallery tiles.
        bool,
        /// Optional selected image used to emphasize a gallery card.
        Option<u32>,
    ),
    /// Display the selected Explore image and its annotation layer.
    Detail(
        /// Detail publication with category labels and optional derived image.
        super::DetailContent,
        /// Whether to show the detail overlay.
        bool,
    ),
    /// Show the labels prepared for an inference result.
    Prediction(
        /// Shared prediction or Live object content to draw.
        std::sync::Arc<PredictionContent>,
    ),
    /// Combine Live object captions with editable capture regions.
    LiveRegions {
        /// Display source supplying the Live geometry and object labels.
        content: std::sync::Arc<PredictionContent>,
        /// Regions paired with per-rectangle display flags for the editor.
        rectangles: Vec<(crate::generated::VisualRegion, bool, bool)>,
        /// Whether the overlay should expose crop resize handles.
        resize_handles: bool,
        /// Optional compatibility decision for continuing an active pointer across frames.
        continue_drag: Option<bool>,
    },
    /// Display independently selectable validation layers.
    Validation(
        /// Prepared sample content used for both validation layers.
        std::sync::Arc<ValidationContent>,
        /// Whether the ground-truth layer is requested.
        bool,
        /// Whether the prediction layer is requested.
        bool,
    ),
    /// Omit the caption layer for this surface.
    Hidden,
}

/// Location information accompanying a label during overlay traversal.
struct LabelGeometry<'a> {
    /// Borrowed annotation box in source coordinates.
    bounds: &'a crate::generated::AnnotationBox,
    /// Logical atlas slot for a gallery label, absent for a single image.
    gallery_slot: Option<u32>,
}

impl Source {
    /// Borrow prediction content from plain inference and editable Live overlays.
    fn prediction(&self) -> Option<&Arc<PredictionContent>> {
        match self {
            Self::Prediction(content) | Self::LiveRegions { content, .. } => Some(content),
            _ => None,
        }
    }

    /// Split enabled validation overlays into separate passes and keep other sources in one pass.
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
    /// Visit visible labels with their geometry, category, styling and prepared caption.
    fn visit(
        &self,
        mut label: impl FnMut(
            u16,
            LabelGeometry<'_>,
            &str,
            &crate::generated::AnnotationColor,
            usize,
            Option<&crate::generated::ExploreOverlay>,
            &CachedLabel,
        ),
    ) {
        match self {
            Self::Gallery(snapshot, true, _) => {
                for (slot, item) in paired_labels(&snapshot.metadata).flatten() {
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
                            LabelGeometry {
                                bounds: &item.box_,
                                gallery_slot: Some(slot),
                            },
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
                            LabelGeometry {
                                bounds: &object.box_,
                                gallery_slot: None,
                            },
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
                        LabelGeometry {
                            bounds,
                            gallery_slot: None,
                        },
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

/// Wrap a full-size shader widget with source-aligned overlays and Live capture information.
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
    Labelled {
        surface,
        transform_surface,
        placement,
        source,
        repaint,
        show_fps,
        control_id,
    }
    .wrap(
        iced::widget::shader(program)
            .width(Fill)
            .height(Fill)
            .into(),
    )
}

/// Decoration aligning labels, gallery interaction and optional timing with a shader child.
struct Labelled {
    /// Publication used to draw the underlying image.
    surface: Surface,
    /// Surface identity used to resolve the viewport transform.
    transform_surface: Surface,
    /// Content fitting or grid layout shared with the shader.
    placement: super::Placement,
    /// Overlay data and visibility controls for the current view.
    source: Source,
    /// Whether incomplete presentation can request additional painting.
    repaint: bool,
    /// Whether to expose the child's frame meter.
    show_fps: bool,
    /// Stable widget identity used to associate workspace observations.
    control_id: &'static str,
}

/// Display inputs determining whether a cached caption layout remains reusable.
#[derive(Clone, Copy, PartialEq)]
struct CaptionView {
    /// Publication being annotated when a frame is present.
    frame: Option<super::FrameReady>,
    /// Projected image bounds after viewport transformation.
    geometry: PlacementGeometry,
    /// Source pixel crop currently mapped onto the image.
    region: [u32; 4],
    /// Visible intersection in display coordinates.
    clip: Rectangle,
    /// Optional output scale for this caption layout.
    scale_factor: Option<f32>,
}

/// Widget-local caches for caption placement and Live region masking.
#[derive(Default)]
struct CaptionLayout {
    /// Weak content identity and view used for the last layout pass.
    current: Option<(std::sync::Weak<PredictionContent>, CaptionView)>,
    /// Projected areas that must remain free of caption glyphs.
    exclusions: Vec<Rectangle>,
    /// Indices and placements of labels surviving clipping and exclusions.
    visible: Vec<(usize, CaptionPlacement)>,
    /// Cached complement of the applied Live crop regions.
    crop_mask: CropMask,
    /// Display rectangles covering areas outside the applied crops.
    masked: Vec<Rectangle>,
    #[cfg(test)]
    preparations: usize,
}

/// Reusable geometry representing sampled pixels excluded by Live crops. Rebuild on layout changes
/// and reuse the rectangles across incoming frames.
#[derive(Default)]
struct CropMask {
    /// Last capture geometry used to compute crop gaps.
    geometry: Option<crate::generated::LiveFrameGeometry>,
    /// Uncovered rectangles relative to the sampled image origin.
    gaps: Vec<Rectangle>,
    /// Reusable output buffer for subtracting another applied crop.
    scratch: Vec<Rectangle>,
}

impl CropMask {
    /// Recompute uncovered rectangles only on geometry changes, leaving image and inference buffers
    /// intact.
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
            let (x, y) = super::geometry::sampled_origin(crop, sampled, |v| v as f32);
            let area = Rectangle {
                x,
                y,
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
    /// Reuse matching layout or project the current labels, clip and exclusion regions.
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
            if let Some(placement) = label
                .caption
                .place(bounds, view.clip, &self.exclusions, false)
            {
                self.visible.push((index, placement));
            }
        }
    }
}

/// Check the clipped background and overhanging glyph footprint against every excluded area.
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

impl Decoration for Labelled {
    /// Interior-mutable caption cache retained alongside the decorated shader.
    type State = RefCell<CaptionLayout>;

    /// Release prediction caches when the overlay changes to a different content family.
    fn reconcile(&self, state: &mut Self::State) {
        if self.source.prediction().is_none() {
            *state.get_mut() = CaptionLayout::default();
        }
    }

    /// Expose the active FPS meter to child operations when requested.
    fn operate(&self, child: &widget::Tree, operation: &mut dyn widget::Operation) {
        if self.show_fps
            && let Some(meter) = &child.state.downcast_ref::<WorkspaceViewport>().fps
        {
            meter.operate(operation);
        }
    }

    /// Rebind an ongoing Live drag according to coordinate compatibility before forwarding input.
    fn before_input(&self, child: &mut widget::Tree) {
        if let Source::LiveRegions {
            continue_drag: Some(compatible),
            ..
        } = &self.source
        {
            let state = child.state.downcast_mut::<WorkspaceViewport>();
            state.viewport.rebind_pointer(self.surface, *compatible);
        }
    }

    /// Refresh gallery hover on pointer motion or departure and forward the original event.
    fn input<'e, M>(
        &self,
        _: &mut Self::State,
        input: Input<'_>,
        event: &'e Event,
        shell: &mut Shell<'_, M>,
    ) -> Option<&'e Event> {
        if let Source::Gallery(snapshot, ..) = &self.source
            && let Event::Mouse(
                motion @ (mouse::Event::CursorMoved { .. }
                | mouse::Event::CursorEntered
                | mouse::Event::CursorLeft),
            ) = event
        {
            let state = input.child.state.downcast_ref::<WorkspaceViewport>();
            // Gutters and exit events produce no image gesture. Update only
            // the local outline, independently of coalesced application focus.
            let hover = if matches!(motion, mouse::Event::CursorLeft) {
                None
            } else {
                self.visible_geometry(state, input.bounds, input.viewport)
                    .and_then(|(placement, geometry, clip)| {
                        snapshot
                            .sheet_and_hover(placement, geometry, clip, input.cursor)
                            .1
                    })
            };
            if state.gallery_hover.replace(hover) != hover {
                shell.request_redraw();
            }
        }
        Some(event)
    }

    /// Schedule visible incomplete presentation and meter refreshes without redrawing a covered
    /// empty atlas.
    fn redraw<M>(
        &self,
        tree: &mut widget::Tree,
        _: iced::time::Instant,
        visible: Option<Rectangle>,
        shell: &mut Shell<'_, M>,
    ) {
        // Input, offers, layout and exposure already wake the window. A
        // visible incomplete presentation may need another draw. The meter
        // schedules only its next text refresh and observes intervening draws.
        // The gallery's empty panel completely covers its still-mounted atlas.
        if !matches!(&self.source, Source::Gallery(content, ..) if content.is_empty())
            && let Some(clip) = visible
            && clip.width > 0.0
            && clip.height > 0.0
        {
            if self.repaint || super::renderer::drawing_fallback(self.surface, self.placement) {
                #[cfg(test)]
                SELF_REQUESTS.set(SELF_REQUESTS.get() + 1);
                shell.request_redraw();
            } else if self.show_fps
                && crate::workspace_fps::visible(clip)
                && let Some(meter) = &tree.children[0]
                    .state
                    .downcast_ref::<WorkspaceViewport>()
                    .fps
            {
                shell.request_redraw_at(meter.next_refresh());
            }
        }
    }

    /// Compose the child with card styling, labels and timing feedback for the visible area.
    fn draw<M>(&self, frame: Frame<'_, M>, renderer: &mut iced::Renderer) {
        let state = frame.tree.children[0]
            .state
            .downcast_ref::<WorkspaceViewport>();
        if matches!(self.source, Source::Gallery(..)) {
            state.card_rgba.set(u32::from_le_bytes(
                frame.theme.tokens().neutral_background1.into_rgba8(),
            ));
        }
        frame.draw(renderer);
        let Frame {
            tree,
            theme,
            layout,
            cursor,
            viewport,
            ..
        } = frame;
        self.draw_labels(
            state,
            tree.state.downcast_ref::<RefCell<CaptionLayout>>(),
            renderer,
            theme,
            layout,
            cursor,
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

impl Labelled {
    /// Resolve the effective placement and image rectangle within the visible viewport.
    fn visible_geometry(
        &self,
        state: &WorkspaceViewport,
        widget_bounds: Rectangle,
        viewport: &Rectangle,
    ) -> Option<(super::Placement, PlacementGeometry, Rectangle)> {
        let mut bounds = widget_bounds;
        let mut placement = self.placement;
        if let Source::Gallery(snapshot, ..) = &self.source {
            bounds.y += super::gallery::row_offset(placement, &snapshot.metadata, bounds.width);
            placement = super::gallery::rebind(placement, &snapshot.metadata);
        }
        let geometry = placement_geometry(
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
        )?;
        let clip = widget_bounds
            .intersection(viewport)?
            .intersection(&geometry)?;
        Some((placement, geometry, clip))
    }

    /// Project and paint enabled overlays against the displayed sample and clip.
    fn draw_labels(
        &self,
        state: &WorkspaceViewport,
        prediction_layout: &RefCell<CaptionLayout>,
        renderer: &mut iced::Renderer,
        theme: &Theme,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        state.gallery_hover.set(None);
        if matches!(self.source, Source::Hidden | Source::Detail(_, false)) {
            return;
        }
        let Some((placement, geometry, clip)) =
            self.visible_geometry(state, layout.bounds(), viewport)
        else {
            return;
        };
        super::gallery::observe_theme(theme);
        let mut region = self.surface.content_region();
        let mut sheet = None;
        if let Source::Gallery(snapshot, labels, selected) = &self.source {
            let (grid, hover) = snapshot.sheet_and_hover(placement, geometry, clip, cursor);
            state.gallery_hover.set(hover);
            renderer.with_layer(clip, |renderer| {
                snapshot.draw_cards(renderer, theme, grid, clip, hover, *selected);
            });
            if !labels {
                return;
            }
            sheet = Some((grid, snapshot.metadata.gallery.layout.cardextent));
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
                    |category, label, _name, _color, catalog_count, overlay, cached| {
                        let first = &label.bounds.first;
                        let mut draw = |rect, cell: Option<Rectangle>| {
                            let Some(label_clip) =
                                cell.map_or(Some(clip), |bounds| bounds.intersection(&clip))
                            else {
                                return false;
                            };
                            let Some(placement) =
                                cached.place(rect, label_clip, &[], cell.is_some())
                            else {
                                return false;
                            };
                            cached.draw(renderer, &placement);
                            true
                        };
                        let painted = if let Some(slot) = label.gallery_slot {
                            let Some((grid, extent)) = sheet else { return };
                            let anchor = Point::new(first.x, first.y);
                            let mut on_tile = |(point, preview)| {
                                draw(
                                    Rectangle::new(point, Size::new(cached.width, 19.0)),
                                    Some(preview),
                                )
                            };
                            let thumb = on_tile(grid.project(slot, anchor, extent));
                            let focus = grid.feature.is_some_and(|(focused, rect)| {
                                slot == focused
                                    && on_tile(grid.project_in(slot, anchor, extent as f32, rect))
                            });
                            thumb || focus
                        } else {
                            draw(
                                projection.label_bounds(first, cached.width),
                                cached.cell.map(|cell| projection.bounds(cell)),
                            )
                        };
                        if !painted {
                            return;
                        }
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

/// Convert a native annotation color into an Iced drawing color.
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
    use crate::presentation_surface::gallery::tests::{gallery_fixture, gallery_label};

    fn viewer_program(surface: Surface, show_fps: bool) -> Program<()> {
        Program {
            live_capture: None,
            show_fps,
            input: None,
            local: None,
            publish: None,
            surface,
            placement: super::super::Placement::Contain,
            role: crate::presentation_surface::Role::Viewer,
            control_id: crate::view::workspace::STABLE_ID,
        }
    }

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
        let factor = crate::generated::UpscaleImageMetadata::OUTPUT_SCALE;
        let derived = PredictionContent::from_live(metadata.clone()).with_upscale(Arc::new(
            crate::view_model::test_support::upscale_metadata(
                frame,
                crate::view_model::test_support::upscale_frame(frame, frame.revision),
                crate::view_model::test_support::bootstrapped()
                    .annotation
                    .snapshot
                    .unwrap()
                    .ui
                    .scene,
            ),
        ));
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
        let mut renderer = crate::test_support::widgets::renderer();
        let canvas = Rectangle::with_size(Size::new(128.0, 96.0));
        let limits = layout::Limits::new(canvas.size(), canvas.size());
        let element_for = |source, surface, repaint, show_fps| {
            view(viewer_program(surface, show_fps), source, repaint)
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
            (prediction.clone(), offered, false, true, canvas, false),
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
                let mut shell = crate::test_support::widgets::shell(&mut messages);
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
                } else if fps && crate::workspace_fps::visible(clip) {
                    let meter = tree.children[0]
                        .state
                        .downcast_ref::<WorkspaceViewport>()
                        .fps
                        .as_ref()
                        .unwrap();
                    iced::window::RedrawRequest::At(meter.next_refresh())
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
        let mut renderer = crate::test_support::widgets::renderer();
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
                let labelled = Labelled {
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
                    mouse::Cursor::Unavailable,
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
                None,
            )
            .caption_layers();
            assert!(
                matches!(&layers[0], Source::Gallery(value, labels, None) if std::sync::Arc::ptr_eq(&value.metadata, &explore) && *labels == visible)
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
    fn card_captions_are_lazy_and_count_only_the_paired_visible_image() {
        let mut native = gallery_fixture(2, 2, [(72, true), (11, false), (31, true)]);
        native.gallery.layout.roworigin = 1;
        native.dataset.classnames = vec![crate::generated::ClassName {
            value: "tile".into(),
        }];
        native.dataset.palette = vec![crate::generated::AnnotationColor {
            hue: 120.0,
            saturation: 1.0,
            value: 1.0,
        }];
        native.labels = vec![
            gallery_label(72, 14.0, 20.0),
            gallery_label(72, 18.0, 20.0),
            gallery_label(11, 22.0, 20.0), // another image, same cached category
            gallery_label(11, 114.0, 20.0),
            gallery_label(31, 14.0, 120.0),
            gallery_label(72, 18.0, 120.0),
            gallery_label(31, 114.0, 120.0), // unused cell
            gallery_label(72, -1.0, 20.0),
        ];
        let visited = |gallery: &Arc<GalleryContent>, visible| {
            let mut seen = Vec::new();
            Source::Gallery(gallery.clone(), visible, None).visit(
                |_, label, name, _, _, _, cached| {
                    assert_eq!(name, "tile");
                    assert!(std::ptr::eq(cached, gallery.captions.get(0).unwrap()));
                    let point = &label.bounds.first;
                    seen.push((label.gallery_slot.unwrap(), point.x, point.y));
                },
            );
            seen
        };
        let gallery = Arc::new(GalleryContent::new(Arc::new(native.clone())));
        let original = [(0, 14.0, 20.0), (0, 18.0, 20.0), (2, 14.0, 120.0)];
        assert_eq!(visited(&gallery, true), original);
        assert!(visited(&gallery, false).is_empty());
        assert_eq!(gallery.label_counts, [2, 0, 1]);
        assert!(gallery.cards.get().is_none());
        let cards = gallery.card_captions();
        assert_eq!(cards.len(), 3);
        assert!(std::ptr::eq(cards, gallery.card_captions()));

        native.frame.revision += 1;
        native.gallery.layout.roworigin = 0;
        native.order.visibleindices.swap(0, 2);
        native.gallery.slots[1] = true;
        let replacement = Arc::new(GalleryContent::new(Arc::new(native)));
        assert_eq!(replacement.label_counts, [0, 1, 1]);
        assert_eq!(
            visited(&replacement, true),
            [(1, 114.0, 20.0), (2, 18.0, 120.0)]
        );
        assert_eq!(visited(&gallery, true), original);
        assert_eq!(gallery.label_counts, [2, 0, 1]);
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
        let mut paired = gallery_fixture(1, 1, [(0, true)]);
        paired.dataset = native.dataset.clone();
        paired.overlay = native.overlay.clone();
        paired.labels = vec![crate::generated::ExploreLabel {
            box_: native.scene.objects[0].box_.clone(),
            category: 0,
            compiledindex: 0,
        }];
        let gallery = Arc::new(GalleryContent::new(Arc::new(paired)));
        assert_eq!(gallery.label_counts, [1]);
        assert_eq!(gallery.captions.get(0).unwrap().text, "人é🙂");
        assert_eq!(gallery.captions.get(0).unwrap().width, 30.5);
        assert_eq!(CachedLabel::new(String::new(), Color::BLACK).width, 20.0);
        for _ in 0..3 {
            let mut count = 0;
            Source::Gallery(gallery.clone(), true, None).visit(
                |category, label, name, color, _, _, cached| {
                    count += 1;
                    assert_eq!(label.gallery_slot, Some(0));
                    assert_eq!(label.bounds, &native.scene.objects[0].box_);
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
            assert_eq!(count, 1);
        }
        let native = Arc::new(native);
        let original = super::super::DetailContent::new(native.clone(), None);
        let mut derived = crate::view_model::test_support::upscale_metadata(
            &native.frame,
            crate::view_model::test_support::upscale_frame(&native.frame, native.frame.revision),
            native.scene.clone(),
        );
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
                |category, label, name, color, categories, overlay, cached| {
                    count += 1;
                    assert_eq!((category, categories, name), (1, 2, "人é🙂"));
                    assert_eq!(label.gallery_slot, None);
                    assert_eq!(label.bounds.first.x, 123.0);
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
        let mut native = gallery_fixture(1, 1, [(0, true)]);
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
            object.box_.first = AnnotationPoint {
                x: position as f32,
                y: 2.0,
            };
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
                (
                    Source::Gallery(gallery.clone(), visible, None),
                    &gallery.captions,
                ),
                (
                    Source::Detail(detail.clone(), visible),
                    detail.labels.as_ref(),
                ),
            ] {
                let mut seen = Vec::new();
                source.visit(|category, label, name, color, count, overlay, cached| {
                    seen.push((category, label.bounds.first.x, name.to_owned()));
                    assert_eq!(
                        label.gallery_slot,
                        matches!(source, Source::Gallery(..)).then_some(0)
                    );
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
        Source::Detail(filtered, true).visit(|category, label, _, _, _, _, _| {
            seen.push((category, label.bounds.first.x));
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
        let mut derived = crate::view_model::test_support::upscale_metadata(
            paired.frame(),
            paired.frame().clone(),
            model.annotation.snapshot.unwrap().ui.scene,
        );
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
        let program = |show_fps| viewer_program(surface, show_fps);
        let _renderer_cleanup = super::super::TestRendererCleanup;
        let mut renderer = crate::test_support::widgets::renderer();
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
            let mut shell = crate::test_support::widgets::shell(&mut messages);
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
        assert_eq!(
            first_redraw,
            iced::window::RedrawRequest::At(
                tree.children[0]
                    .state
                    .downcast_ref::<WorkspaceViewport>()
                    .fps
                    .as_ref()
                    .unwrap()
                    .next_refresh()
            )
        );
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
    fn settled_gallery_repaints_only_when_the_visible_hover_changes() {
        use crate::presentation_surface as surface;
        use crate::test_support::widgets::{pointer_event, renderer};
        use crate::view_model::test_support;
        use iced::window::RedrawRequest::{NextFrame, Wait};

        let _cleanup = surface::TestRendererCleanup;
        surface::reset_test_releases();
        let mut snapshot = test_support::explore_snapshot();
        snapshot.ready = true;
        snapshot.mode = crate::generated::ExploreMode::Gallery;
        snapshot.dataset.identity = 12;
        snapshot.dataset.imagecount = 3;
        snapshot.order.matchingcount = 3;
        snapshot.order.visibleindices = vec![2, 0, 1];
        snapshot.gallery.slots = vec![true, false, true];
        snapshot.viewport.columns = 2;
        snapshot.viewport.rowcount = 2;
        snapshot.viewport.extent = crate::generated::VisualExtent {
            width: 320,
            height: 320,
        };
        test_support::gallery_layout(&mut snapshot);
        let image = test_support::gallery_image(&snapshot);
        let offered = test_support::offer_explore(&image, 1);
        let frame = offered.frame.unwrap();
        assert!(surface::accept_publication(frame));
        surface::complete_sample(frame);
        let mut model = test_support::bootstrapped();
        model.explore.snapshot = Some(snapshot);
        surface::reconcile_completed(offered, &model);
        let mut program = viewer_program(offered, false);
        program.placement = surface::gallery::placement(&image);
        program.role = surface::Role::Auxiliary;
        program.control_id = crate::view::explore::GALLERY_WORKSPACE_ID;
        program.local = Some(Arc::new(|gesture| {
            (gesture.kind == surface::SurfaceGestureKind::Pointer && gesture.sample.pressed)
                .then_some(())
        }));
        let paired = surface::gallery::matching(Some(frame)).unwrap();
        let mut element = view(program, Source::Gallery(paired, false, Some(1)), false);
        let mut tree = widget::Tree::new(&element);
        tree.diff(&mut element);
        let mut renderer = renderer();
        let size = Size::new(320.0, 320.0);
        let node =
            element
                .as_widget_mut()
                .layout(&mut tree, &renderer, &layout::Limits::new(size, size));
        let clip = Rectangle::with_size(Size::new(320.0, 280.0));
        let painted = |tree: &widget::Tree| {
            tree.children[0]
                .state
                .downcast_ref::<WorkspaceViewport>()
                .gallery_hover
                .get()
        };
        let paint = |renderer: &mut iced::Renderer, cursor, clip| {
            renderer.reset(Rectangle::with_size(size));
            element.as_widget().draw(
                &tree,
                renderer,
                &crate::fluent_theme::app_theme(false),
                &renderer::Style::default(),
                Layout::new(&node),
                cursor,
                &clip,
            );
        };
        paint(
            &mut renderer,
            mouse::Cursor::Available(Point::new(80.0, 70.0)),
            clip,
        );
        assert_eq!(painted(&tree), Some(0));
        paint(
            &mut renderer,
            mouse::Cursor::Available(Point::new(80.0, 285.0)),
            clip,
        );
        assert_eq!(painted(&tree), None);
        let _ = renderer.screenshot(
            &iced::widget::shader::Viewport::with_physical_size(Size::new(320, 320), 1.0),
            Color::WHITE,
        );
        surface::reconcile_completed(offered, &model);
        assert_eq!(surface::gallery::displayed().unwrap().0.frame, Some(frame));

        let mut send = |event, cursor, expected, activated| {
            let mut messages = Vec::new();
            let mut shell = crate::test_support::widgets::shell(&mut messages);
            element.as_widget_mut().update(
                &mut tree,
                &event,
                Layout::new(&node),
                cursor,
                &renderer,
                &mut shell,
                &clip,
            );
            assert_eq!(shell.redraw_request(), expected);
            assert_eq!(!shell.is_empty(), activated);
        };
        let first = Point::new(80.0, 70.0);
        let held = Point::new(240.0, 70.0);
        let motion = |position| Event::Mouse(mouse::Event::CursorMoved { position });
        for miss in [
            Point::new(160.0, 70.0),  // gutter
            Point::new(80.0, 145.0),  // caption
            Point::new(240.0, 230.0), // unused final slot
        ] {
            send(
                motion(first),
                mouse::Cursor::Available(first),
                NextFrame,
                false,
            );
            let nearby = Point::new(81.0, 71.0);
            send(
                motion(nearby),
                mouse::Cursor::Available(nearby),
                Wait,
                false,
            );
            send(
                motion(miss),
                mouse::Cursor::Available(miss),
                NextFrame,
                false,
            );
            send(motion(miss), mouse::Cursor::Available(miss), Wait, false);
            send(
                pointer_event(true, false, miss),
                mouse::Cursor::Available(miss),
                Wait,
                false,
            );
        }
        send(
            motion(first),
            mouse::Cursor::Available(first),
            NextFrame,
            false,
        );
        let outside = Point::new(80.0, 285.0);
        send(
            motion(outside),
            mouse::Cursor::Available(outside),
            NextFrame,
            false,
        );
        send(
            motion(first),
            mouse::Cursor::Available(first),
            NextFrame,
            false,
        );
        send(
            Event::Mouse(mouse::Event::CursorLeft),
            mouse::Cursor::Unavailable,
            NextFrame,
            false,
        );
        send(
            Event::Mouse(mouse::Event::CursorEntered),
            mouse::Cursor::Available(first),
            NextFrame,
            false,
        );
        send(
            motion(held),
            mouse::Cursor::Available(held),
            NextFrame,
            false,
        );
        send(
            pointer_event(true, false, held),
            mouse::Cursor::Available(held),
            Wait,
            true,
        );
    }

    #[test]
    fn gallery_labels_share_source_scale_and_clip_with_images_and_hits() {
        let mut native = gallery_fixture(4, 4, (72..88).map(|index| (index, true)));
        native.gallery.layout.roworigin = 3;
        native.labels = vec![
            gallery_label(73, 100.0, 0.0),
            gallery_label(77, 100.0, 100.0),
            gallery_label(85, 100.0, 330.0),
        ];
        let bounds = Rectangle {
            x: 15.0,
            y: -37.25,
            width: 600.0,
            height: 450.0,
        };
        let geometry = placement_geometry(
            bounds,
            (400, 400),
            super::super::gallery::placement(&native),
            super::super::ViewTransform::FIT,
        )
        .unwrap();
        let sheet = Sheet::new(geometry, 4, 1.0);
        let extent = native.gallery.layout.cardextent;
        let mut projected = paired_labels(&native).map(|paired| {
            let (slot, label) = paired.unwrap();
            let point = &label.box_.first;
            let (anchor, preview) = sheet.project(slot, Point::new(point.x, point.y), extent);
            (
                slot,
                Rectangle::new(anchor, Size::new(153.0, 19.0)),
                preview,
            )
        });
        let (_, above, _) = projected.next().unwrap();
        let (slot, label, preview) = projected.next().unwrap();
        let (_, below, _) = projected.next().unwrap();
        assert_eq!(slot, 5);
        assert_eq!(label.x, 183.0);
        assert_eq!(label.y, 118.75);
        assert_eq!(sheet.hit(label.position(), 16), Some(5));
        assert_eq!(
            sheet.source(slot, label.position(), extent),
            Point::new(100.0, 100.0)
        );
        let clip = Rectangle {
            x: 15.0,
            y: 0.0,
            width: 600.0,
            height: 450.0,
        };
        let caption = CachedLabel::new("Gallery".into(), Color::BLACK);
        let placed = caption
            .place(label, preview.intersection(&clip).unwrap(), &[], true)
            .unwrap();
        assert_eq!(placed.background.width, preview.width);
        assert_eq!(placed.glyph_clip, preview);
        assert!(above.intersection(&clip).is_none());
        assert!(below.intersection(&clip).is_none());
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
            source.visit(|category, label, name, color, count, _, _| {
                labels.push((
                    category,
                    label.bounds.clone(),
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
                snapshot.overlay.showlabels,
                None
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
