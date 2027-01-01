use super::{FrameReady, Placement, Surface};
use crate::generated::{
    ExploreAtlasLayout, ExploreImageMetadata, ExploreLabel, ExploreMode, VisualFrame,
};
use crate::studio::layout::{Number, number};
use iced::{Point, Rectangle, Size};
use std::sync::Arc;

thread_local! {
    //// Last observed gallery theme for integration reporting on this thread.
    static DARK: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

/// Record whether the active theme is dark when integration reporting is enabled.
pub(super) fn observe_theme(theme: &crate::fluent_theme::Theme) {
    if crate::integration_control::reporting_enabled() {
        DARK.with(|value| value.set(theme.is_dark()));
    }
}

/// Report a dark gallery only during enabled integration observation.
pub(super) fn dark() -> bool {
    crate::integration_control::reporting_enabled() && DARK.with(|value| value.get())
}

/// Dataset, source frame and viewing mode identifying Explore presentation demand.
#[derive(Clone, Debug, PartialEq)]
pub(crate) struct GalleryIdentity {
    /// Identity distinguishing the originating dataset across navigation.
    pub(crate) dataset: u64,
    /// Requested visual frame including its source and content.
    pub(crate) frame: VisualFrame,
    /// Explore display mode active for this selection.
    pub(crate) mode: ExploreMode,
}

impl GalleryIdentity {
    /// Read the current Explore selection from paired presentation metadata.
    pub(crate) fn selected() -> Option<Self> {
        let (dataset, mode, frame) = super::metadata::explore_selection()?;
        Some(Self {
            dataset,
            mode,
            frame,
        })
    }

    /// Capture identity directly from metadata accompanying a published image.
    pub(crate) fn paired(image: &ExploreImageMetadata) -> Self {
        Self {
            dataset: image.dataset.identity,
            frame: image.frame.clone(),
            mode: image.mode,
        }
    }

    /// Check dataset and source identity independently of the frame sequence.
    fn owns(&self, dataset: u64, frame: &VisualFrame) -> bool {
        self.dataset == dataset && self.frame.source == frame.source
    }

    /// Compare dataset and source across a possible temporary switch into Detail.
    pub(crate) fn same_context(&self, other: &Self) -> bool {
        self.owns(other.dataset, &other.frame)
    }

    /// Test whether a prepared gallery belongs to this selection's dataset and source.
    pub(crate) fn contains(&self, content: &super::GalleryContent) -> bool {
        self.owns(content.metadata.dataset.identity, &content.metadata.frame)
    }

    /// Require gallery mode, identical dataset and the complete selected frame.
    pub(crate) fn matches(&self, image: &ExploreImageMetadata) -> bool {
        image.mode == ExploreMode::Gallery
            && self.mode == image.mode
            && self.dataset == image.dataset.identity
            && self.frame == image.frame
    }
}

/// Validate atlas dimensions, circular row bounds, viewport agreement and visible slot counts.
pub(super) fn valid_layout(snapshot: &ExploreImageMetadata) -> bool {
    let layout = &snapshot.gallery.layout;
    layout.columns != 0
        && layout.cardextent != 0
        && layout.rowcount != 0
        && layout.rowcount <= layout.rowcapacity
        && layout.roworigin < layout.rowcapacity
        && layout.columns.checked_mul(layout.cardextent) == Some(snapshot.frame.extent.width)
        && layout.rowcapacity.checked_mul(layout.cardextent) == Some(snapshot.frame.extent.height)
        && layout.firstrow == snapshot.viewport.firstrow
        && layout.rowcount == snapshot.viewport.rowcount
        && layout.columns == snapshot.viewport.columns
        && snapshot.gallery.slots.len() == snapshot.order.visibleindices.len()
        && snapshot.gallery.slots.len() as u64
            <= u64::from(layout.columns) * u64::from(layout.rowcount)
}

/// The published label stream and native selection both address the logical
/// atlas, independent of the high-water allocation and its current row origin.
pub(crate) fn source_slot(layout: &ExploreAtlasLayout, point: Point) -> Option<u32> {
    if layout.cardextent == 0
        || !point.x.is_finite()
        || !point.y.is_finite()
        || point.x < 0.0
        || point.y < 0.0
    {
        return None;
    }
    let column = point.x as u32 / layout.cardextent;
    let row = point.y as u32 / layout.cardextent;
    if column >= layout.columns || row >= layout.rowcount {
        return None;
    }
    row.checked_mul(layout.columns)?.checked_add(column)
}

/// Signal a published caption anchor that cannot be mapped to a logical slot.
#[derive(Debug)]
pub(crate) struct InvalidLabelAnchor;

/// Skip unpaired labels, but let composition checks reject malformed anchors.
/// A pending slot can still be selected through `source_slot`.
pub(crate) fn paired_labels(
    snapshot: &ExploreImageMetadata,
) -> impl Iterator<Item = Result<(u32, &ExploreLabel), InvalidLabelAnchor>> {
    snapshot.labels.iter().filter_map(move |label| {
        let anchor = &label.box_.first;
        let Some(slot) = source_slot(&snapshot.gallery.layout, Point::new(anchor.x, anchor.y))
        else {
            return Some(Err(InvalidLabelAnchor));
        };
        (snapshot.gallery.slots.get(slot as usize) == Some(&true)
            && snapshot.order.visibleindices.get(slot as usize) == Some(&label.compiledindex))
        .then_some(Ok((slot, label)))
    })
}

/// A row retains its full square pitch for scrolling and cache admission.
/// Only its inset square samples CUDA pixels. The source coordinates here
/// and in the label stream are logical, before circular row placement.
#[derive(Clone, Copy, Debug)]
pub(crate) struct Sheet {
    /// Display rectangle occupied by the tile grid or thumbnail strip.
    bounds: Rectangle,
    /// Number of cards per row, always at least one.
    columns: u32,
    /// Distance between successive tile origins in display units.
    pitch: f32,
    /// Margin separating the card face from the edges of its pitch.
    pub(crate) inset: f32,
    /// Space reserved for text below the image, zero for small tiles.
    pub(crate) caption: f32,
    /// Optional featured slot and enlarged preview bounds.
    pub(crate) feature: Option<(u32, Rectangle)>,
}

impl Sheet {
    /// Derive tile pitch and scale-limited margins and caption height from the available width.
    pub(crate) fn new(bounds: Rectangle, columns: u32, scale: f32) -> Self {
        let columns = columns.max(1);
        let pitch = bounds.width / columns as f32;
        Self {
            bounds,
            columns,
            pitch,
            inset: (pitch * 0.05).min(number(Number::TileInset) * scale),
            caption: if pitch >= number(Number::CaptionMin) * scale {
                (number(Number::CaptionHeight) * scale).min(pitch * 0.4)
            } else {
                0.0
            },
            feature: None,
        }
    }

    /// Find the featured image in the displayed first row, defaulting to slot zero if its identity
    /// is absent.
    pub(crate) fn displayed(
        bounds: Rectangle,
        image: &ExploreImageMetadata,
        placement: Placement,
        scale: f32,
    ) -> Self {
        let sheet = Self::new(bounds, image.gallery.layout.columns, scale);
        let Placement::GalleryGrid {
            featured: Some(index),
            ..
        } = placement
        else {
            return sheet;
        };
        let slot = image
            .order
            .visibleindices
            .iter()
            .take(sheet.columns as usize)
            .position(|&id| id == index)
            .unwrap_or(0) as u32;
        sheet.with_strip(slot, number(Number::StripHeight) * scale)
    }

    /// Reserve a bounded thumbnail strip and center a square preview in the remaining space.
    fn with_strip(mut self, slot: u32, height: f32) -> Self {
        let region = self.bounds;
        let pitch = self.pitch.min(height).min(region.height * 0.4);
        if pitch <= 0.0 {
            return self;
        }
        let side = region.width.min(region.height - pitch);
        self.feature = Some((
            slot,
            Rectangle {
                x: region.center_x() - side * 0.5,
                y: region.y + (region.height - pitch - side) * 0.5,
                width: side,
                height: side,
            },
        ));
        self.pitch = pitch;
        self.inset = self.inset.min(pitch * 0.05);
        self.caption = 0.0;
        self.bounds = Rectangle {
            x: region.center_x() - pitch * self.columns as f32 * 0.5,
            y: region.y + region.height - pitch,
            width: pitch * self.columns as f32,
            height: pitch,
        };
        self
    }

    /// Write card margins and featured strip dimensions into the renderer geometry.
    pub(super) fn write_geometry(self, key: &mut super::geometry::GeometryKey) {
        key.inset = self.inset;
        key.caption = self.caption;
        if let Some((slot, focus)) = self.feature {
            key.featured_slot = slot;
            key.strip_pitch = self.pitch;
            key.strip_y = self.bounds.y - key.image.y;
            key.focus_size = focus.width;
        }
    }

    /// Compute the inset square occupied by a logical card.
    pub(crate) fn card(self, slot: u32) -> Rectangle {
        let side = self.pitch - self.inset * 2.0;
        Rectangle::new(
            Point::new(
                self.bounds.x + (slot % self.columns) as f32 * self.pitch + self.inset,
                self.bounds.y + (slot / self.columns) as f32 * self.pitch + self.inset,
            ),
            Size::new(side, side),
        )
    }

    /// Return the square image area inside a card after accounting for its caption.
    pub(crate) fn preview(self, slot: u32) -> Rectangle {
        let card = self.card(slot);
        Rectangle {
            x: card.x + self.caption * 0.5,
            width: card.width - self.caption,
            height: card.height - self.caption,
            ..card
        }
    }

    /// Format the first preview's local offset and size for browser diagnostics.
    #[cfg(target_arch = "wasm32")]
    pub(crate) fn trace_fields(self) -> String {
        let first = self.preview(0);
        format!(
            ",\"preview_x\":{},\"preview_y\":{},\"preview_size\":{}",
            first.x - self.bounds.x,
            first.y - self.bounds.y,
            first.width
        )
    }

    /// Derive the card corner radius from its current inset.
    pub(super) fn radius(self) -> f32 {
        self.inset * 0.75
    }

    /// Find a visible preview under the pointer while excluding gutters and rounded corners.
    pub(super) fn hit(self, point: Point, count: usize) -> Option<u32> {
        if let Some((slot, focus)) = self.feature
            && focus.contains(point)
            && (slot as usize) < count
        {
            return Some(slot);
        }
        if !self.bounds.contains(point) {
            return None;
        }
        let column = ((point.x - self.bounds.x) / self.pitch) as u32;
        let row = ((point.y - self.bounds.y) / self.pitch) as u32;
        let slot = row.checked_mul(self.columns)?.checked_add(column)?;
        if column >= self.columns || slot as usize >= count || !self.preview(slot).contains(point) {
            return None;
        }
        let card = self.card(slot);
        let radius = self.radius();
        let outside = |distance: f32| (distance.abs() - (card.width * 0.5 - radius)).max(0.0);
        let dx = outside(point.x - card.center_x());
        let dy = outside(point.y - card.center_y());
        (dx * dx + dy * dy <= radius * radius).then_some(slot)
    }

    /// Project a logical atlas point into a slot's normal preview and return its clip.
    pub(crate) fn project(self, slot: u32, point: Point, extent: u32) -> (Point, Rectangle) {
        let side = extent as f32;
        self.project_in(slot, point, side, self.preview(slot))
    }

    /// Map logical tile coordinates into an explicitly chosen preview rectangle.
    pub(super) fn project_in(
        self,
        slot: u32,
        point: Point,
        side: f32,
        preview: Rectangle,
    ) -> (Point, Rectangle) {
        let scale = preview.width / side;
        let anchor = Point::new(
            preview.x + (point.x - (slot % self.columns) as f32 * side) * scale,
            preview.y + (point.y - (slot / self.columns) as f32 * side) * scale,
        );
        (anchor, preview)
    }

    /// Map a display point back into its logical cell, keeping rounding inside the far edges.
    pub(crate) fn source(self, slot: u32, point: Point, extent: u32) -> Point {
        let preview = match self.feature {
            Some((image, rect)) if image == slot && rect.contains(point) => rect,
            _ => self.preview(slot),
        };
        let side = extent as f32;
        let scale = side / preview.width;
        let coordinate = |cell: u32, offset: f32| {
            // Keep roundoff at a right/bottom edge in the sampled cell.
            (cell as f32 * side + offset * scale).min(((cell + 1) as f32 * side).next_down())
        };
        Point::new(
            coordinate(slot % self.columns, point.x - preview.x),
            coordinate(slot / self.columns, point.y - preview.y),
        )
    }
}

/// Obtain shared gallery metadata for a pending frame if one is supplied.
pub(crate) fn matching(frame: Option<FrameReady>) -> Option<Arc<super::GalleryContent>> {
    super::metadata::pending(frame?).and_then(|metadata| metadata.content.gallery().cloned())
}

/// Return the surface and gallery content currently selected for display, excluding Detail.
pub(crate) fn displayed() -> Option<(Surface, Arc<super::GalleryContent>)> {
    match super::explore_display(None)? {
        super::ExploreDisplay::Gallery(surface, gallery) => Some((surface, gallery)),
        super::ExploreDisplay::Detail(..) => None,
    }
}

/// Check whether a pending gallery frame has yet to become the displayed publication.
pub(crate) fn awaiting_display(frame: FrameReady) -> bool {
    matching(Some(frame)).is_some()
        && displayed().is_none_or(|(surface, _)| surface.frame != Some(frame))
}

/// Construct a gallery grid from metadata without a featured image.
pub(crate) fn placement(snapshot: &ExploreImageMetadata) -> Placement {
    project(snapshot, None)
}

/// Refresh the grid from new metadata while retaining the previous featured identity.
pub(super) fn rebind(previous: Placement, snapshot: &ExploreImageMetadata) -> Placement {
    project(snapshot, previous.featured())
}

/// Project circular atlas geometry and optional featured image into a gallery placement.
pub(crate) fn project(snapshot: &ExploreImageMetadata, featured: Option<u32>) -> Placement {
    let layout = &snapshot.gallery.layout;
    Placement::GalleryGrid {
        first_row: layout.firstrow,
        featured,
        columns: layout.columns,
        rows: layout.rowcount,
        row_capacity: layout.rowcapacity,
        row_origin: layout.roworigin,
    }
}

/// Compute the vertical display offset between requested and published rows outside featured mode.
pub(super) fn row_offset(layout: Placement, snapshot: &ExploreImageMetadata, width: f32) -> f32 {
    match layout {
        Placement::GalleryGrid {
            featured: Some(_), ..
        } => 0.0,
        Placement::GalleryGrid {
            columns, first_row, ..
        } => {
            width
                * (snapshot.gallery.layout.firstrow as f32
                    / snapshot.gallery.layout.columns.max(1) as f32
                    - first_row as f32 / columns.max(1) as f32)
        }
        Placement::Contain | Placement::Fitted | Placement::FixedGrid { .. } => 0.0,
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::super::{
        SampleRead, accept_publication, assert_releases, metadata, reset_test_releases,
        retire_publication,
    };
    use super::*;
    use crate::generated::{AnnotationBox, AnnotationPoint, ExploreMode};

    fn frame_ready() -> FrameReady {
        FrameReady {
            source_high: 0,
            source_low: 0,
            direct_sampling: false,
            high: 1,
            low: 2,
            layer: 0,
            slot: 0,
            content_session: 1,
            content_sequence: 41,
            presentation_revision: 51,
            content_width: 400,
            content_height: 400,
        }
    }

    fn gallery_snapshot() -> ExploreImageMetadata {
        gallery_fixture(4, 4, [])
    }

    pub(crate) fn gallery_fixture(
        columns: u32,
        rows: u32,
        cards: impl IntoIterator<Item = (u32, bool)>,
    ) -> ExploreImageMetadata {
        let mut snapshot = crate::generated::fixture_exploreimagemetadata().unwrap();
        snapshot.mode = ExploreMode::Gallery;
        (snapshot.order.visibleindices, snapshot.gallery.slots) = cards.into_iter().unzip();
        snapshot.order.matchingcount = snapshot.order.visibleindices.len() as u32;
        snapshot.frame = crate::view_model::test_support::visual_frame(
            crate::generated::PresentationSourceKind::Explore,
            41,
        );
        snapshot.frame.extent = crate::generated::VisualExtent {
            width: columns * 100,
            height: rows * 100,
        };
        snapshot.frame.sourceextent = snapshot.frame.extent.clone();
        snapshot.frame.content.width = snapshot.frame.extent.width;
        snapshot.frame.content.height = snapshot.frame.extent.height;
        snapshot.viewport = crate::generated::ExploreViewport {
            columns,
            rowcount: rows,
            firstrow: 0,
            extent: snapshot.frame.extent.clone(),
        };
        crate::view_model::test_support::gallery_image_layout(&mut snapshot);
        snapshot
    }

    pub(crate) fn gallery_label(compiledindex: u32, x: f32, y: f32) -> ExploreLabel {
        ExploreLabel {
            compiledindex,
            category: 0,
            box_: AnnotationBox {
                first: AnnotationPoint { x, y },
                second: AnnotationPoint {
                    x: x + 40.0,
                    y: y + 40.0,
                },
            },
        }
    }

    #[test]
    fn contact_sheet_round_trips_real_slots_and_excludes_gutters_captions_and_padding() {
        for columns in [1, 3, 4, 10] {
            let mut snapshot = gallery_fixture(columns, 3, (0..=columns).map(|i| (i + 72, i != 0)));
            snapshot.frame.extent.height = 600;
            snapshot.gallery.layout.rowcapacity = 6;
            snapshot.gallery.layout.roworigin = 5;
            assert!(valid_layout(&snapshot));
            let layout = &snapshot.gallery.layout;
            let valid = snapshot.order.visibleindices.len();
            snapshot.labels = vec![
                gallery_label(72, 10.0, 20.0),            // selectable, still pending
                gallery_label(72, 10.0, 120.0),           // wrong image
                gallery_label(72 + columns, 10.0, 120.0), // first wrapped row
                gallery_label(72 + columns, 10.0, 220.0), // unused cell
            ];
            let mut labels = paired_labels(&snapshot);
            let (slot, label) = labels.next().unwrap().unwrap();
            assert!(std::ptr::eq(label, &snapshot.labels[2]));
            assert_eq!(slot, columns);
            assert!(labels.next().is_none());
            for dpi in [1.0, 1.5, 2.0] {
                let pitch = 800.0 * dpi / columns as f32;
                let bounds = Rectangle::new(
                    Point::new(13.25 * dpi, -37.5 * dpi),
                    Size::new(800.0 * dpi, pitch * 3.0),
                );
                let sheet = Sheet::new(bounds, columns, dpi);
                assert_eq!(sheet.caption > 0.0, columns < 10);
                assert_eq!(sheet.hit(sheet.card(0).position(), valid), None);
                assert_eq!(
                    sheet.hit(Point::new(bounds.x, bounds.y + pitch * 0.5), valid),
                    None
                );
                assert_eq!(sheet.hit(sheet.preview(columns + 1).center(), valid), None);
                let preview = sheet.preview(columns);
                if sheet.caption > 0.0 {
                    assert_eq!(
                        sheet.hit(
                            Point::new(preview.center_x(), preview.y + preview.height + 1.0),
                            valid
                        ),
                        None
                    );
                }
                for point in [
                    Point::new(0.5, 50.0),
                    Point::new(99.5, 150.0),
                    Point::new(52.5, 199.5),
                ] {
                    let slot = source_slot(layout, point).unwrap();
                    let (screen, preview) = sheet.project(slot, point, layout.cardextent);
                    assert_eq!(preview, sheet.preview(slot));
                    assert_eq!(sheet.hit(screen, valid), Some(slot));
                    let source = sheet.source(slot, screen, layout.cardextent);
                    assert!(
                        (point.x - source.x).abs() < 0.001 && (point.y - source.y).abs() < 0.001
                    );
                }
            }
        }
    }

    #[test]
    fn filmstrip_and_focus_address_the_same_logical_cell() {
        for columns in [1, 3, 4, 10] {
            let slot = columns - 1;
            let snapshot = gallery_fixture(columns, 1, (0..columns).map(|i| (91 - i, i != slot)));
            let extent = snapshot.gallery.layout.cardextent;
            let count = snapshot.order.visibleindices.len();
            let anchor = Point::new((slot as f32 + 0.25) * extent as f32, extent as f32 * 0.6);
            for dpi in [1.0, 1.5, 2.0] {
                let bounds = Rectangle::new(
                    Point::new(35.5 * dpi, 44.25 * dpi),
                    Size::new(712.0 * dpi, 600.0 * dpi),
                );
                let sheet = Sheet::new(bounds, columns, dpi).with_strip(slot, 132.0 * dpi);
                let (selected, focus) = sheet.feature.unwrap();
                assert_eq!(slot, selected);
                assert!(focus.y + focus.height <= sheet.bounds.y);
                assert!(sheet.hit(sheet.card(slot).position(), count).is_none());
                assert!(sheet.hit(bounds.position(), count).is_none());
                for rect in [sheet.preview(slot), focus] {
                    let (screen, clip) = sheet.project_in(slot, anchor, extent as f32, rect);
                    assert_eq!(clip, rect);
                    assert_eq!(sheet.hit(screen, count), Some(slot));
                    assert_eq!(sheet.hit(screen, count - 1), None);
                    let source = sheet.source(slot, screen, extent);
                    assert!(
                        (source.x - anchor.x).abs() < 0.001 && (source.y - anchor.y).abs() < 0.001
                    );
                    assert_eq!(source_slot(&snapshot.gallery.layout, source), Some(slot));
                }
            }
        }
    }

    #[test]
    fn malformed_gallery_anchors_are_distinct_from_unpaired_cells() {
        let mut snapshot = gallery_fixture(2, 1, [(72, true)]);
        snapshot.labels = vec![
            gallery_label(72, 120.0, 10.0), // well-formed unused cell
            gallery_label(72, f32::NAN, 10.0),
            gallery_label(72, 10.0, f32::INFINITY),
            gallery_label(72, -0.5, 10.0),
            gallery_label(72, 10.0, -0.5),
            gallery_label(72, 200.0, 10.0),
            gallery_label(72, 10.0, 100.0),
            gallery_label(72, 0.0, 0.0),
        ];
        let mut labels = paired_labels(&snapshot);
        for _ in 0..6 {
            assert!(matches!(labels.next(), Some(Err(InvalidLabelAnchor))));
        }
        assert!(matches!(labels.next(), Some(Ok((0, _)))));
        assert!(labels.next().is_none());
    }

    #[test]
    fn gallery_metadata_is_immutable_across_dataset_and_label_changes() {
        reset_test_releases();
        let mut snapshot = gallery_snapshot();
        snapshot.dataset.identity = 11;
        let frame = frame_ready();
        metadata::install_explore(frame, &snapshot);
        let original = matching(Some(frame)).unwrap();
        snapshot.dataset.identity = 12;
        snapshot.revision += 1;
        snapshot.overlay.showlabels = !snapshot.overlay.showlabels;
        assert!(Arc::ptr_eq(&matching(Some(frame)).unwrap(), &original));
        let next = FrameReady {
            slot: 1,
            presentation_revision: frame.presentation_revision + 1,
            ..frame
        };
        metadata::install_explore(next, &snapshot);
        assert_eq!(matching(Some(next)).unwrap().metadata.dataset.identity, 12);
        assert_eq!(matching(Some(frame)).unwrap().metadata.dataset.identity, 11);
    }

    #[test]
    fn gallery_copy_completion_and_encoder_custody_are_independent_of_application_observations() {
        reset_test_releases();
        let mut snapshot = gallery_snapshot();
        let frame = frame_ready();
        metadata::install_explore(frame, &snapshot);
        assert!(accept_publication(frame));
        let read = SampleRead::acquire(frame).unwrap();
        let mut pending = metadata::pending(frame).unwrap();
        pending.read = Some(read.clone());
        let surface = pending.surface;
        let mut image = super::super::ImagePublication {
            surface,
            completed: None,
            retained_read: None,
            pending_sample: Some(pending),
            content: metadata::Content::default(),
            placement: placement(&snapshot),
        };
        let mut model = crate::view_model::test_support::bootstrapped();
        model.presentation = None;
        model.explore.snapshot = None;
        assert!(image.submitted_draw(surface).is_none());
        super::super::authorize_draw(Some(frame));
        assert!(image.submitted_draw(surface).is_some());
        assert!(image.promote(frame, &model).is_none());
        image.complete(frame);
        assert!(image.promote(frame, &model).is_some());
        assert_eq!(image.retained(), Some(surface));
        snapshot.frame.revision += 1;
        snapshot.frame.extent.height = 500;
        snapshot.viewport.rowcount = 5;
        snapshot.viewport.firstrow = 1;
        snapshot.viewport.extent = snapshot.frame.extent.clone();
        crate::view_model::test_support::gallery_image_layout(&mut snapshot);
        let next = FrameReady {
            slot: 1,
            content_sequence: snapshot.frame.revision,
            content_height: 500,
            presentation_revision: frame.presentation_revision + 1,
            ..frame
        };
        assert!(matching(Some(next)).is_none());
        metadata::install_explore(next, &snapshot);
        assert_eq!(matching(Some(next)).unwrap().metadata.viewport.rowcount, 5);
        assert_eq!(
            image.content.gallery().unwrap().metadata.viewport.rowcount,
            4
        );
        retire_publication(frame);
        drop(image);
        assert_releases(&[]);
        drop(read);
        assert_releases(&[frame]);
    }

    #[test]
    fn retained_rows_keep_their_document_origin_through_grid_replacement() {
        let mut retained = gallery_snapshot();
        // Four drawn rows can occupy five physical rows in this circular atlas.
        retained.frame.extent.height = 500;
        retained.frame.sourceextent.height = 500;
        retained.frame.content.height = 500;
        retained.viewport.firstrow = 1;
        crate::view_model::test_support::gallery_image_layout(&mut retained);
        assert!(valid_layout(&retained));
        let newer = Placement::GalleryGrid {
            columns: 4,
            rows: 5,
            row_capacity: 5,
            row_origin: 0,
            first_row: 2,
            featured: None,
        };
        assert_eq!(row_offset(newer, &retained, 600.0), -150.0);
        assert_eq!(row_offset(placement(&retained), &retained, 600.0), 0.0);
        retained.viewport.rowcount = 5;
        retained.viewport.extent.height = 500;
        retained.viewport.firstrow = 10;
        crate::view_model::test_support::gallery_image_layout(&mut retained);
        assert!(valid_layout(&retained));
        let earlier = Placement::GalleryGrid {
            columns: 4,
            rows: 4,
            row_capacity: 4,
            row_origin: 0,
            first_row: 2,
            featured: None,
        };
        assert_eq!(row_offset(earlier, &retained, 600.0), 1200.0);
    }

    #[test]
    fn detail_return_keeps_independent_retained_gallery_read_custody() {
        reset_test_releases();
        let mut snapshot = gallery_snapshot();
        let original = frame_ready();
        metadata::install_explore(original, &snapshot);
        let original_facts = matching(Some(original)).unwrap();
        assert!(accept_publication(original));
        let encoded_draw = SampleRead::acquire(original).unwrap();
        retire_publication(original);
        assert_releases(&[]);
        snapshot.revision += 20;
        let returned = FrameReady {
            slot: 1,
            presentation_revision: original.presentation_revision + 2,
            ..original
        };
        metadata::install_explore(returned, &snapshot);
        let returned_facts = matching(Some(returned)).unwrap();
        assert_eq!(returned_facts.metadata.frame, original_facts.metadata.frame);
        assert_eq!(
            returned_facts.metadata.gallery,
            original_facts.metadata.gallery
        );
        assert!(accept_publication(returned));
        let returned_read = SampleRead::acquire(returned).unwrap();
        drop(encoded_draw);
        assert_releases(&[original]);
        retire_publication(returned);
        assert_releases(&[original]);
        drop(returned_read);
        assert_releases(&[original, returned]);
    }

    #[test]
    fn circular_layout_stays_with_the_exact_displayed_product() {
        reset_test_releases();
        let mut snapshot = gallery_snapshot();
        snapshot.viewport.rowcount = 5;
        snapshot.viewport.extent.height = 500;
        snapshot.frame.extent.height = 800;
        crate::view_model::test_support::gallery_image_layout(&mut snapshot);
        snapshot.gallery.layout.roworigin = 7;
        let physical = FrameReady {
            content_height: 800,
            ..frame_ready()
        };
        assert!(physical.matches_content(&snapshot.frame));
        assert!(valid_layout(&snapshot));
        metadata::install_explore(physical, &snapshot);
        let retained = matching(Some(physical)).unwrap();
        assert_eq!(retained.metadata.gallery.layout.roworigin, 7);
        let mut replacement = snapshot.clone();
        replacement.revision += 1;
        replacement.gallery.layout.roworigin = 0;
        assert_eq!(
            matching(Some(physical))
                .unwrap()
                .metadata
                .gallery
                .layout
                .roworigin,
            7
        );
        replacement.frame.revision += 1;
        replacement.viewport.rowcount = 6;
        replacement.viewport.extent.height = 600;
        replacement.gallery.layout.rowcount = 6;
        let newer = FrameReady {
            content_sequence: replacement.frame.revision,
            ..physical
        };
        metadata::install_explore(newer, &replacement);
        assert_eq!(
            matching(Some(newer))
                .unwrap()
                .metadata
                .gallery
                .layout
                .rowcount,
            6
        );
        assert_eq!(retained.metadata.gallery.layout.rowcount, 5);
        assert_eq!(retained.metadata.gallery.layout.roworigin, 7);
    }
}
