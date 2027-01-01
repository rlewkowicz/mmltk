use super::{Surface, gallery};
use crate::generated::{VisualExtent, VisualRegion};
use iced::widget::shader;
use iced::{Event, Point, Rectangle, mouse};

/// Position of a crop handle along one image axis.
#[derive(Clone, Copy, Debug, PartialEq)]
enum Edge {
    /// Start edge at the smaller coordinate.
    Near,
    /// Center of the interval, leaving this axis fixed during edge resizing.
    Middle,
    /// End edge at the larger coordinate.
    Far,
}
use Edge::{Far, Middle, Near};

/// Pair of horizontal and vertical anchors for moving or resizing a crop.
#[derive(Clone, Copy, Debug, PartialEq)]
pub(crate) struct Handle(
    /// Anchor determining horizontal movement of the left or right edge.
    Edge,
    /// Anchor determining vertical movement of the top or bottom edge.
    Edge,
);

/// Clockwise from the upper-left corner, interleaving corners and edge centers.
pub(crate) const HANDLES: [Handle; 8] = [
    Handle(Near, Near),
    Handle(Middle, Near),
    Handle(Far, Near),
    Handle(Far, Middle),
    Handle(Far, Far),
    Handle(Middle, Far),
    Handle(Near, Far),
    Handle(Near, Middle),
];
/// Interior handle translating the crop without resizing it.
pub(crate) const MOVE: Handle = Handle(Middle, Middle);
/// Half-width of a handle's on-screen hit region.
const HANDLE_RADIUS: f32 = 4.0;

/// Compute output pixels per input pixel on each axis for a nonempty input.
pub(crate) fn output_scale(input: &VisualExtent, output: &VisualExtent) -> [f32; 2] {
    [
        output.width as f32 / input.width as f32,
        output.height as f32 / input.height as f32,
    ]
}

/// Express the region origin relative to the sampled origin using the caller's coordinate type.
pub(crate) fn sampled_origin<T: std::ops::Sub<Output = T>>(
    region: &VisualRegion,
    sampled: &VisualRegion,
    coordinate: impl Fn(u32) -> T,
) -> (T, T) {
    (
        coordinate(region.x) - coordinate(sampled.x),
        coordinate(region.y) - coordinate(sampled.y),
    )
}

/// Iterate the eight corner and edge handle boxes around a crop.
pub(crate) fn handle_rectangles(crop: Rectangle) -> impl Iterator<Item = Rectangle> {
    HANDLES.into_iter().map(move |handle| handle.bounds(crop))
}

impl Edge {
    /// Select the start, midpoint or end coordinate of the supplied interval.
    fn position(self, origin: f32, size: f32) -> f32 {
        match self {
            Near => origin,
            Middle => origin + size / 2.0,
            Far => origin + size,
        }
    }

    /// Translate or resize a one-dimensional interval within the extent and length limit.
    fn adjust(
        self,
        moving: bool,
        start: u32,
        length: u32,
        extent: u32,
        maximum: u32,
        delta: i64,
    ) -> (u32, u32) {
        let (start, length, extent, maximum) = (
            i64::from(start),
            i64::from(length),
            i64::from(extent),
            i64::from(maximum),
        );
        let end = start + length;
        let (start, length) = match self {
            Near => {
                let next = (start + delta).clamp((end - maximum).max(0), end - 1);
                (next, end - next)
            }
            Far => (
                start,
                (length + delta).clamp(1, maximum.min(extent - start)),
            ),
            Middle if moving => ((start + delta).clamp(0, extent - length), length),
            Middle => (start, length),
        };
        (start as u32, length as u32)
    }
}

impl Handle {
    /// Locate this handle on the supplied crop rectangle.
    pub(crate) fn point(self, rect: Rectangle) -> Point {
        Point::new(
            self.0.position(rect.x, rect.width),
            self.1.position(rect.y, rect.height),
        )
    }

    /// Center a square handle box on the corresponding crop anchor.
    pub(crate) fn bounds(self, crop: Rectangle) -> Rectangle {
        let point = self.point(crop);
        Rectangle {
            x: point.x - HANDLE_RADIUS,
            y: point.y - HANDLE_RADIUS,
            width: HANDLE_RADIUS * 2.0,
            height: HANDLE_RADIUS * 2.0,
        }
    }

    /// Resolve the hit handle while preserving a movable interior for tiny rectangles.
    pub(crate) fn hit(rect: Rectangle, point: Point) -> Option<Self> {
        let edge = |position: f32, start: f32, length: f32| {
            let near = (position - start).abs();
            let far = (position - start - length).abs();
            // Keep the interior reachable even for tiny on-screen rectangles.
            let radius = (length * 0.25).min(HANDLE_RADIUS + 2.0);
            if near <= radius && near <= far {
                Near
            } else if far <= radius {
                Far
            } else {
                Middle
            }
        };
        if !rect.expand(HANDLE_RADIUS + 2.0).contains(point) {
            return None;
        }
        let part = Self(
            edge(point.x, rect.x, rect.width),
            edge(point.y, rect.y, rect.height),
        );
        (part != MOVE || rect.contains(point)).then_some(part)
    }

    /// Apply a signed drag to a crop within image bounds and maximum dimensions.
    pub(crate) fn bounded_region(
        self,
        region: &VisualRegion,
        extent: &VisualExtent,
        maximum: &VisualExtent,
        delta: (i64, i64),
    ) -> VisualRegion {
        let moving = self == MOVE;
        let (x, width) = self.0.adjust(
            moving,
            region.x,
            region.width,
            extent.width,
            maximum.width,
            delta.0,
        );
        let (y, height) = self.1.adjust(
            moving,
            region.y,
            region.height,
            extent.height,
            maximum.height,
            delta.1,
        );
        VisualRegion {
            x,
            y,
            width,
            height,
        }
    }

    /// Select a grab or directional resize cursor from the active anchors.
    pub(crate) fn interaction(self) -> mouse::Interaction {
        match self {
            Self(Middle, Middle) => mouse::Interaction::Grab,
            Self(Middle, _) => mouse::Interaction::ResizingVertically,
            Self(_, Middle) => mouse::Interaction::ResizingHorizontally,
            Self(Near, Near) | Self(Far, Far) => mouse::Interaction::ResizingDiagonallyDown,
            _ => mouse::Interaction::ResizingDiagonallyUp,
        }
    }
}

/// Policy mapping sampled content into the workspace rectangle.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Placement {
    /// Preserve aspect ratio and allow viewport zoom and pan.
    Contain,
    /// Center the fitted image without interactive transforms.
    Fitted,
    /// Lay out a rectangular grid at the full available width.
    FixedGrid {
        /// Number of horizontal subdivisions of the source image.
        columns: u32,
        /// Number of vertical subdivisions of the source image.
        rows: u32,
    },
    /// Lay out square gallery cards backed by a circular row allocation.
    GalleryGrid {
        /// Number of square cells across the logical atlas.
        columns: u32,
        /// Number of logical rows included in this display.
        rows: u32,
        /// Total physical row slots available for wrapping.
        row_capacity: u32,
        /// Physical slot corresponding to the first logical row.
        row_origin: u32,
        /// Dataset row at the top of this gallery window.
        first_row: u32,
        /// Compiled image identity resolved against the drawn publication to survive row rotation.
        /// This keeps the preview attached to the same image if tiles move.
        featured: Option<u32>,
    },
}

impl Placement {
    /// Return the enlarged image identity only for featured gallery layouts.
    pub(super) fn featured(self) -> Option<u32> {
        if let Self::GalleryGrid { featured, .. } = self {
            featured
        } else {
            None
        }
    }

    /// Reduce gallery allocation height to visible row count while preserving cell pitch.
    pub(super) fn logical_extent(self, physical: (u32, u32)) -> (u32, u32) {
        match self {
            Self::GalleryGrid { columns, rows, .. } if columns != 0 => {
                (physical.0, physical.0 / columns * rows)
            }
            _ => physical,
        }
    }
}

/// Pointer sample expressed in both widget and source content coordinates.
#[derive(Debug, Clone, Copy, PartialEq)]
pub(crate) struct SurfaceSample {
    /// Widget width in logical units, rounded down with a minimum of one.
    pub width: u32,
    /// Widget height in logical units, rounded down with a minimum of one.
    pub height: u32,
    /// Nonnegative horizontal coordinate relative to the widget.
    pub x: u32,
    /// Nonnegative vertical coordinate relative to the widget.
    pub y: u32,
    /// Continuous horizontal content position including the crop origin.
    pub content_x: f32,
    /// Continuous vertical content position including the crop origin.
    pub content_y: f32,
    /// Whether the pointer is held for this sample.
    pub pressed: bool,
}

/// Viewport interaction paired with the content sample that produced it.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct SurfaceGesture {
    /// Transition reported to the local editor or application.
    pub kind: SurfaceGestureKind,
    /// Geometry and button state at the gesture position.
    pub sample: SurfaceSample,
}

/// Distinguishes ordinary pointer samples from terminal and viewport transitions.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SurfaceGestureKind {
    /// Pointer movement or button transition with a valid sample.
    Pointer,
    /// Release outside the image using the last valid sample.
    End,
    /// Invalidate the captured interaction when its source ceases to match.
    Cancel,
    /// Report a change to the image viewport.
    Viewport,
}

/// Local owner of fit, pan and active gesture continuity for a single widget.
#[derive(Debug, Clone)]
pub(crate) struct ViewportOwner {
    /// Whether the control modifier is currently held.
    control_down: bool,
    /// Magnification relative to the aspect-preserving fit.
    pub(super) zoom: f32,
    /// Horizontal pan in logical display units.
    pub(super) pan_x: f32,
    /// Vertical pan in logical display units.
    pub(super) pan_y: f32,
    /// Last position of an in-progress panning gesture.
    pub(super) pan_origin: Option<Point>,
    /// Whether a content press awaits its terminal transition.
    pub(super) pointer_active: bool,
    /// Most recent valid content sample for an out-of-bounds release.
    pub(super) last_pointer_sample: Option<SurfaceSample>,
    /// Session, image and fit revision identifying the retained transform.
    pub(super) content_session: Option<(u64, u64, u64)>,
    /// Capture geometry used to determine compatibility of successive Live images.
    live_capture: Option<crate::generated::LiveFrameGeometry>,
}

impl Default for ViewportOwner {
    /// Start at unit fit with no capture, input or retained source identity.
    fn default() -> Self {
        Self {
            control_down: false,
            zoom: 1.0,
            pan_x: 0.0,
            pan_y: 0.0,
            pan_origin: None,
            pointer_active: false,
            last_pointer_sample: None,
            content_session: None,
            live_capture: None,
        }
    }
}

impl ViewportOwner {
    /// Copy the current zoom and logical offsets for drawing.
    fn transform(&self) -> ViewTransform {
        ViewTransform {
            zoom: self.zoom,
            pan_x: self.pan_x,
            pan_y: self.pan_y,
        }
    }

    /// Return a neutral fit when a new surface has replaced the retained source.
    pub(super) fn transform_for(&self, surface: Surface) -> ViewTransform {
        match surface.transform_identity() {
            Some(session) if self.content_session != Some(session) => ViewTransform::FIT,
            _ => self.transform(),
        }
    }

    /// Require equal capture geometry, session and fit revision for Live continuity.
    fn live_matches(
        &self,
        surface: Surface,
        capture: &crate::generated::LiveFrameGeometry,
    ) -> bool {
        self.live_capture.as_ref() == Some(capture)
            && self
                .content_session
                .zip(surface.transform_identity())
                .is_some_and(|(a, b)| a.0 == b.0 && a.2 == b.2)
    }

    /// Apply the retained transform to matching Live captures across frame revisions.
    pub(super) fn live_transform(
        &self,
        surface: Surface,
        capture: Option<&crate::generated::LiveFrameGeometry>,
    ) -> ViewTransform {
        match capture {
            Some(capture) if self.live_matches(surface, capture) => self.transform(),
            Some(_) => ViewTransform::FIT,
            None => self.transform_for(surface),
        }
    }

    /// View continuity never changes the publication used to authorize pixel reads.
    pub(super) fn bind_live(
        &mut self,
        surface: Surface,
        capture: Option<&crate::generated::LiveFrameGeometry>,
    ) {
        if let Some(capture) = capture {
            if self.live_matches(surface, capture) {
                self.content_session = surface.transform_identity();
            } else {
                self.content_session = None;
            }
        } else if self.live_capture.is_some() {
            self.content_session = None;
        }
        self.live_capture = capture.cloned();
    }

    /// Constrain Live offsets against the fitted image and viewport rectangle.
    fn constrain_live_pan(&mut self, surface: Surface, bounds: Rectangle) {
        if self.live_capture.is_none() {
            return;
        }
        if let Some(image) = placement_geometry(
            bounds,
            surface.display_extent(),
            Placement::Contain,
            self.transform(),
        ) {
            let x = ((image.width - bounds.width) * 0.5).max(0.0);
            let y = ((image.height - bounds.height) * 0.5).max(0.0);
            self.pan_x = self.pan_x.clamp(-x, x);
            self.pan_y = self.pan_y.clamp(-y, y);
        }
    }

    /// The gesture owner can continue its pressed pointer across products that
    /// share the original coordinate space. Other view changes still reset fit.
    pub(super) fn rebind_pointer(&mut self, surface: Surface, compatible: bool) {
        if !self.pointer_active {
            return;
        }
        let next = surface.transform_identity();
        if !compatible {
            self.content_session = None;
        } else if self
            .content_session
            .zip(next)
            .is_some_and(|(a, b)| a.0 == b.0 && a.2 == b.2)
        {
            self.content_session = next;
        }
    }

    /// Cancel stale pointer state and reset the fit when the source identity changes.
    pub(super) fn synchronize_source(&mut self, surface: Surface) -> Option<SurfaceGesture> {
        let Some(session) = surface.transform_identity() else {
            if !surface.valid() {
                self.control_down = false;
            }
            return None;
        };
        if self.content_session == Some(session) {
            return None;
        }
        let cancellation = self.cancel_pointer();
        self.control_down = false;
        self.zoom = 1.0;
        self.pan_x = 0.0;
        self.pan_y = 0.0;
        self.content_session = Some(session);
        cancellation
    }

    /// End an active press with at most one cancellation carrying its last valid position.
    fn cancel_pointer(&mut self) -> Option<SurfaceGesture> {
        self.pan_origin = None;
        let active = std::mem::take(&mut self.pointer_active);
        let mut sample = self.last_pointer_sample.take().filter(|_| active)?;
        sample.pressed = false;
        Some(SurfaceGesture {
            kind: SurfaceGestureKind::Cancel,
            sample,
        })
    }

    /// Reset modifier and pointer state without forwarding an edit.
    pub(super) fn release_input(&mut self) {
        self.control_down = false;
        let _ = self.cancel_pointer();
    }

    /// Finish one captured press using the current sample or the last valid location outside the
    /// image.
    fn finish_pointer(&mut self, sample: Option<SurfaceSample>) -> Option<SurfaceGesture> {
        if !std::mem::take(&mut self.pointer_active) {
            return None;
        }
        let (kind, mut sample) = match sample {
            Some(sample) => (SurfaceGestureKind::Pointer, sample),
            None => (SurfaceGestureKind::End, self.last_pointer_sample?),
        };
        sample.pressed = false;
        self.last_pointer_sample = None;
        Some(SurfaceGesture { kind, sample })
    }

    /// Process source changes, pointer input, pan and zoom into an optional shader action.
    pub(super) fn update<Message>(
        &mut self,
        event: &Event,
        bounds: Rectangle,
        cursor: mouse::Cursor,
        surface: Surface,
        placement: Placement,
        publish: Option<&dyn Fn(SurfaceGesture) -> shader::Action<Message>>,
    ) -> Option<shader::Action<Message>> {
        let cancellation = self.synchronize_source(surface);
        match event {
            Event::Keyboard(iced::keyboard::Event::ModifiersChanged(modifiers)) => {
                self.control_down = modifiers.control();
            }
            Event::Window(iced::window::Event::Unfocused) => self.control_down = false,
            _ => {}
        }
        if let Some(gesture) = cancellation {
            // Retiring the old pointer may publish an edit cancellation. That
            // synthetic transition does not own a wheel event on the new source.
            if matches!(event, Event::Mouse(mouse::Event::WheelScrolled { .. })) {
                return publish.map(|send| send(gesture));
            }
            return Some(publish.map_or_else(shader::Action::capture, |publish| {
                publish(gesture).and_capture()
            }));
        }
        if matches!(
            event,
            Event::Window(iced::window::Event::Unfocused)
                | Event::Touch(iced::touch::Event::FingerLost { .. })
        ) {
            return self
                .cancel_pointer()
                .and_then(|gesture| publish.map(|send| send(gesture).and_capture()));
        }
        self.constrain_live_pan(surface, bounds);
        match event {
            Event::Mouse(mouse::Event::WheelScrolled { delta })
                if self.control_down
                    && surface.valid()
                    && placement == Placement::Contain
                    && cursor.is_over(bounds) =>
            {
                let amount = match delta {
                    mouse::ScrollDelta::Lines { y, .. } => *y * 0.12,
                    mouse::ScrollDelta::Pixels { y, .. } => *y * 0.002,
                };
                let previous = self.zoom;
                self.zoom = (previous * (1.0 + amount)).clamp(
                    if self.live_capture.is_some() {
                        1.0
                    } else {
                        0.25
                    },
                    16.0,
                );
                if self.live_capture.is_some() {
                    if let Some(point) = cursor.position() {
                        let ratio = self.zoom / previous;
                        self.pan_x =
                            (point.x - bounds.center_x()) * (1.0 - ratio) + self.pan_x * ratio;
                        self.pan_y =
                            (point.y - bounds.center_y()) * (1.0 - ratio) + self.pan_y * ratio;
                    }
                    self.constrain_live_pan(surface, bounds);
                }
                Some(shader::Action::request_redraw().and_capture())
            }
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
                if cursor.is_over(bounds) =>
            {
                let publish = publish?;
                let sample = self.sample(bounds, cursor, surface, placement, true);
                self.pointer_active = sample.is_some();
                self.last_pointer_sample = sample;
                Some(sample.map_or_else(shader::Action::capture, |sample| {
                    publish(SurfaceGesture {
                        kind: SurfaceGestureKind::Pointer,
                        sample,
                    })
                    .and_capture()
                }))
            }
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Right))
                if placement == Placement::Contain && cursor.is_over(bounds) =>
            {
                self.pan_origin = cursor.position();
                Some(shader::Action::capture())
            }
            Event::Mouse(mouse::Event::CursorMoved { .. }) => {
                // Iced supplies this event's cursor in the child's coordinate
                // space, including scroll/ancestor transforms and overlay gating.
                if let Some(prior) = self.pan_origin {
                    let position = cursor.position()?;
                    self.pan_x += position.x - prior.x;
                    self.pan_y += position.y - prior.y;
                    self.pan_origin = Some(position);
                    self.constrain_live_pan(surface, bounds);
                    Some(shader::Action::request_redraw().and_capture())
                } else if self.pointer_active {
                    let Some(publish) = publish else {
                        self.pointer_active = false;
                        self.last_pointer_sample = None;
                        return Some(shader::Action::capture());
                    };
                    let sample = self.sample(bounds, cursor, surface, placement, true);
                    if sample.is_some() {
                        self.last_pointer_sample = sample;
                    }
                    Some(sample.map_or_else(shader::Action::capture, |sample| {
                        publish(SurfaceGesture {
                            kind: SurfaceGestureKind::Pointer,
                            sample,
                        })
                        .and_capture()
                    }))
                } else {
                    let publish = publish?;
                    self.sample(bounds, cursor, surface, placement, false)
                        .map(|sample| {
                            publish(SurfaceGesture {
                                kind: SurfaceGestureKind::Viewport,
                                sample,
                            })
                        })
                }
            }
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left))
                if self.pointer_active =>
            {
                let sample = self.sample(bounds, cursor, surface, placement, false);
                Some(match (publish, self.finish_pointer(sample)) {
                    (Some(publish), Some(gesture)) => publish(gesture).and_capture(),
                    _ => shader::Action::capture(),
                })
            }
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Right))
                if self.pan_origin.take().is_some() =>
            {
                Some(shader::Action::capture())
            }
            _ => None,
        }
    }

    /// Map a widget hit to continuous source coordinates, respecting crop and gallery gutters.
    pub(super) fn sample(
        &self,
        bounds: Rectangle,
        cursor: mouse::Cursor,
        mut surface: Surface,
        mut placement: Placement,
        pressed: bool,
    ) -> Option<SurfaceSample> {
        let point = cursor.position_in(bounds)?;
        let mut origin_y = 0.0;
        let gallery = if matches!(placement, Placement::GalleryGrid { .. }) {
            let (shown, snapshot) = gallery::displayed()?;
            origin_y = gallery::row_offset(placement, &snapshot.metadata, bounds.width);
            surface = shown;
            placement = gallery::rebind(placement, &snapshot.metadata);
            Some(snapshot)
        } else {
            None
        };
        surface.frame?;
        let geometry = placement_geometry(
            Rectangle {
                x: 0.0,
                y: origin_y,
                width: bounds.width,
                height: bounds.height,
            },
            surface.display_extent(),
            placement,
            self.transform_for(surface),
        )?;
        let (content_x, content_y) = if let Some(snapshot) = gallery {
            let layout = &snapshot.metadata.gallery.layout;
            let sheet = gallery::Sheet::displayed(geometry, &snapshot.metadata, placement, 1.0);
            let slot = sheet.hit(point, snapshot.metadata.order.visibleindices.len())?;
            let source = sheet.source(slot, point, layout.cardextent);
            (source.x, source.y)
        } else {
            inverse_content_point(geometry, point, surface.content_extent())?
        };
        let [crop_x, crop_y, _, _] = surface.content_region();
        Some(SurfaceSample {
            width: bounds.width.max(1.0) as u32,
            height: bounds.height.max(1.0) as u32,
            x: point.x.max(0.0) as u32,
            y: point.y.max(0.0) as u32,
            content_x: content_x + crop_x as f32,
            content_y: content_y + crop_y as f32,
            pressed,
        })
    }
}

/// Local magnification and translation applied after initial fitting.
#[derive(Debug, Clone, Copy)]
pub(super) struct ViewTransform {
    /// Multiplier on the fitted width and height.
    pub(super) zoom: f32,
    /// Horizontal displacement from the centered fit.
    pub(super) pan_x: f32,
    /// Vertical displacement from the centered fit.
    pub(super) pan_y: f32,
}

impl ViewTransform {
    /// Identity transform with unit zoom and zero translation.
    pub(super) const FIT: Self = Self {
        zoom: 1.0,
        pan_x: 0.0,
        pan_y: 0.0,
    };
}

/// Displayed rectangle used for both drawing and inverse pointer mapping.
pub(super) type PlacementGeometry = Rectangle;

/// Resolve a valid image rectangle, rejecting empty dimensions and inconsistent grid geometry.
pub(super) fn placement_geometry(
    bounds: Rectangle,
    content: (u32, u32),
    placement: Placement,
    transform: ViewTransform,
) -> Option<PlacementGeometry> {
    if ![
        bounds.x,
        bounds.y,
        bounds.width,
        bounds.height,
        transform.zoom,
        transform.pan_x,
        transform.pan_y,
    ]
    .iter()
    .all(|value| value.is_finite())
        || bounds.width <= 0.0
        || bounds.height <= 0.0
        || content.0 == 0
        || content.1 == 0
    {
        return None;
    }
    let (base_width, base_height) = match placement {
        Placement::Contain | Placement::Fitted => {
            let aspect = content.0 as f32 / content.1 as f32;
            if bounds.width / bounds.height > aspect {
                (bounds.height * aspect, bounds.height)
            } else {
                (bounds.width, bounds.width / aspect)
            }
        }
        Placement::FixedGrid { columns, rows }
            if columns != 0 && rows != 0 && content.0 % columns == 0 && content.1 % rows == 0 =>
        {
            (
                bounds.width,
                bounds.width * content.1 as f32 / content.0 as f32,
            )
        }
        Placement::FixedGrid { .. } => return None,
        Placement::GalleryGrid {
            columns,
            rows,
            row_capacity,
            row_origin,
            ..
        } if columns != 0
            && rows != 0
            && rows <= row_capacity
            && row_origin < row_capacity
            && content.0 % columns == 0
            && content.1 % row_capacity == 0
            && content.0 / columns == content.1 / row_capacity =>
        {
            if matches!(
                placement,
                Placement::GalleryGrid {
                    featured: Some(_),
                    ..
                }
            ) {
                (bounds.width, bounds.height)
            } else {
                (bounds.width, bounds.width / columns as f32 * rows as f32)
            }
        }
        Placement::GalleryGrid { .. } => return None,
    };
    let (zoom, pan_x, pan_y) = match placement {
        Placement::Contain => (transform.zoom, transform.pan_x, transform.pan_y),
        Placement::Fitted | Placement::GalleryGrid { .. } | Placement::FixedGrid { .. } => {
            (1.0, 0.0, 0.0)
        }
    };
    let width = base_width * zoom;
    let height = base_height * zoom;
    Some(PlacementGeometry {
        x: bounds.x + (bounds.width - width) * 0.5 + pan_x,
        y: bounds.y
            + if matches!(placement, Placement::Contain | Placement::Fitted) {
                (bounds.height - height) * 0.5 + pan_y
            } else {
                0.0
            },
        width,
        height,
    })
}

/// Map a finite point inside the half-open image bounds into source coordinates.
pub(super) fn inverse_content_point(
    geometry: PlacementGeometry,
    point: Point,
    content: (u32, u32),
) -> Option<(f32, f32)> {
    if !point.x.is_finite()
        || !point.y.is_finite()
        || point.x < geometry.x
        || point.y < geometry.y
        || point.x >= geometry.x + geometry.width
        || point.y >= geometry.y + geometry.height
        || content.0 == 0
        || content.1 == 0
    {
        return None;
    }
    Some(source_boundary(geometry, point, content))
}

/// Clamp a dragged position to source boundaries including the right and bottom edges. Pointer
/// capture can continue outside the fitted image.
pub(crate) fn source_boundary(image: Rectangle, point: Point, extent: (u32, u32)) -> (f32, f32) {
    (
        ((point.x - image.x) / image.width).clamp(0.0, 1.0) * extent.0 as f32,
        ((point.y - image.y) / image.height).clamp(0.0, 1.0) * extent.1 as f32,
    )
}

/// Scale a logical rectangle into physical display coordinates.
pub(crate) fn physical_bounds(bounds: Rectangle, scale: f32) -> Rectangle {
    Rectangle {
        x: bounds.x * scale,
        y: bounds.y * scale,
        width: bounds.width * scale,
        height: bounds.height * scale,
    }
}

/// Convert logical pan offsets to physical pixels at the supplied display scale.
pub(super) fn physical_pan(transform: ViewTransform, scale: f32) -> (f32, f32) {
    (transform.pan_x * scale, transform.pan_y * scale)
}

/// Values determining sampling and placement uniforms for a prepared draw.
#[derive(Debug, Clone, Copy, PartialEq)]
pub(super) struct GeometryKey {
    /// Destination rectangle of the placed image.
    pub(super) image: Rectangle,
    /// Normalized dimensions of the sampled region within the allocation.
    pub(super) uv_scale: [f32; 2],
    /// Normalized top-left offset of the sampled region.
    pub(super) uv_offset: [f32; 2],
    /// Column and row counts, both zero for a single image.
    pub(super) grid: [u32; 2],
    /// Packed color of the background behind gallery previews.
    pub(super) card_rgba: u32,
    /// Number of populated display slots exposed to the gallery shader.
    pub(super) visible: u32,
    /// Physical row capacity and origin for circular atlas addressing.
    pub(super) atlas: [u32; 2],
    /// Display margin between adjacent card faces and their tile edges.
    pub(super) inset: f32,
    /// Vertical space reserved for the gallery caption.
    pub(super) caption: f32,
    /// Encoded featured preview selection used by the gallery shader.
    pub(super) featured_slot: u32,
    /// Distance between adjacent thumbnail origins in featured mode.
    pub(super) strip_pitch: f32,
    /// Vertical offset of the thumbnail strip.
    pub(super) strip_y: f32,
    /// Side length of the enlarged gallery preview.
    pub(super) focus_size: f32,
}

/// Derive draw geometry and normalized crop coordinates before adding any gallery-specific styling.
pub(super) fn geometry_key(
    surface: Surface,
    bounds: Rectangle,
    placement: Placement,
    transform: ViewTransform,
) -> Option<GeometryKey> {
    let [x, y, width, height] = surface.content_region();
    let aspect = surface.display_aspect().unwrap_or((width, height));
    let image = placement_geometry(bounds, aspect, placement, transform)?;
    let grid = match placement {
        Placement::Contain | Placement::Fitted => [0, 0],
        Placement::GalleryGrid { columns, rows, .. } | Placement::FixedGrid { columns, rows } => {
            [columns, rows]
        }
    };
    Some(GeometryKey {
        image,
        uv_scale: [
            width as f32 / surface.width as f32,
            height as f32 / surface.height as f32,
        ],
        uv_offset: [
            x as f32 / surface.width as f32,
            y as f32 / surface.height as f32,
        ],
        grid,
        card_rgba: 0,
        visible: 0,
        inset: 0.0,
        caption: 0.0,
        featured_slot: 0,
        strip_pitch: 0.0,
        strip_y: 0.0,
        focus_size: 0.0,
        atlas: match placement {
            Placement::GalleryGrid {
                row_capacity,
                row_origin,
                ..
            } => [row_capacity, row_origin],
            Placement::Contain | Placement::Fitted | Placement::FixedGrid { .. } => [0, 0],
        },
    })
}

#[cfg(test)]
mod tests {
    use super::super::{same_allocation, surface_for_content_session};
    use super::*;
    use crate::view_model::test_support::physical_frame as frame_ready;
    #[test]
    fn original_aspect_separates_sampling_placement_and_inverse_coordinates() {
        let mut frame = crate::view_model::test_support::visual_frame(
            crate::generated::PresentationSourceKind::Explore,
            1,
        );
        frame.extent = crate::generated::VisualExtent {
            width: 640,
            height: 480,
        };
        frame.sourceextent = crate::generated::VisualExtent {
            width: 4000,
            height: 1000,
        };
        let mut surface = surface_for_content_session(1);
        for content in [[0, 0, 640, 480], [0, 160, 640, 160]] {
            frame.content = crate::generated::VisualRegion {
                x: content[0],
                y: content[1],
                width: content[2],
                height: content[3],
            };
            surface.configure_original(&frame, &frame, true);
            let bounds = Rectangle::with_size(iced::Size::new(800.0, 600.0));
            let key =
                geometry_key(surface, bounds, Placement::Contain, ViewTransform::FIT).unwrap();
            assert_eq!((key.image.width, key.image.height), (800.0, 200.0));
            assert_eq!(key.uv_scale, [1.0, content[3] as f32 / 480.0]);
            assert_eq!(key.uv_offset, [0.0, content[1] as f32 / 480.0]);
            assert_eq!(
                inverse_content_point(
                    key.image,
                    Point::new(400.0, 300.0),
                    surface.content_extent()
                ),
                Some((320.0, content[3] as f32 / 2.0))
            );
            surface.configure_original(&frame, &frame, false);
            let canvas = placement_geometry(
                bounds,
                surface.display_extent(),
                Placement::Contain,
                ViewTransform::FIT,
            )
            .unwrap();
            assert_eq!((canvas.width, canvas.height), (800.0, 600.0));
            surface.configure_original(&frame, &frame, true);
            assert_eq!(surface.content_region(), content);
        }
    }

    #[test]
    fn rectangular_fixed_grid_shares_border_geometry_without_scroll_or_zoom() {
        let bounds = Rectangle {
            x: 11.0,
            y: 17.0,
            width: 400.0,
            height: 450.0,
        };
        let placement = Placement::FixedGrid {
            columns: 2,
            rows: 3,
        };
        let transform = ViewTransform {
            zoom: 3.0,
            pan_x: 20.0,
            pan_y: 40.0,
        };
        let geometry = placement_geometry(bounds, (512, 576), placement, transform).unwrap();
        assert_eq!(
            (geometry.x, geometry.y, geometry.width, geometry.height),
            (11.0, 17.0, 400.0, 450.0)
        );
        assert_eq!(
            inverse_content_point(geometry, Point::new(211.0, 167.0), (512, 576)),
            Some((256.0, 192.0))
        );
        assert_eq!(placement.logical_extent((512, 576)), (512, 576));
    }

    #[test]
    fn viewport_keeps_fit_pan_and_zoom_local() {
        let mut viewport = ViewportOwner::default();
        viewport.zoom = 2.0;
        viewport.pan_x = 12.0;
        viewport.pan_y = -4.0;
        let transform = viewport.transform();
        assert_eq!(transform.zoom, 2.0);
        assert_eq!(transform.pan_x, 12.0);
        assert_eq!(transform.pan_y, -4.0);
        assert_eq!(physical_pan(transform, 1.5), (18.0, -6.0));

        let state = crate::view_model::test_support::screen_editing();
        let image = crate::view_model::test_support::live_image(&state, 1, true);
        let capture = image.capture;
        let mut surface = surface_for_content_session(1);
        surface.viewer_identity = Some((1, 1));
        let bounds = Rectangle::with_size(iced::Size::new(640.0, 480.0));
        let cursor = mouse::Cursor::Available(Point::new(240.0, 180.0));
        let wheel = |y| {
            Event::Mouse(mouse::Event::WheelScrolled {
                delta: mouse::ScrollDelta::Lines { x: 0.0, y },
            })
        };
        viewport.bind_live(surface, Some(&capture));
        viewport.synchronize_source(surface);
        let before = viewport
            .sample(bounds, cursor, surface, Placement::Contain, false)
            .unwrap();
        let assert_plain_wheel_ignored = |viewport: &mut ViewportOwner, surface| {
            assert!(
                viewport
                    .update::<()>(
                        &wheel(8.0),
                        bounds,
                        cursor,
                        surface,
                        Placement::Contain,
                        None,
                    )
                    .is_none()
            );
            assert_eq!(viewport.zoom, 1.0);
        };
        assert_plain_wheel_ignored(&mut viewport, surface);
        let control = Event::Keyboard(iced::keyboard::Event::ModifiersChanged(
            iced::keyboard::Modifiers::CTRL,
        ));
        viewport.update::<()>(
            &control,
            bounds,
            mouse::Cursor::Unavailable,
            surface,
            Placement::Contain,
            None,
        );
        for step in [1.0, -1.0, 8.0] {
            let initial = viewport.zoom;
            viewport.update::<()>(
                &wheel(step),
                bounds,
                cursor,
                surface,
                Placement::Contain,
                None,
            );
            assert!((viewport.zoom - initial) * step > 0.);
            let after = viewport
                .sample(bounds, cursor, surface, Placement::Contain, false)
                .unwrap();
            assert!((before.content_x - after.content_x).abs() < 0.001);
            assert!((before.content_y - after.content_y).abs() < 0.001);
        }
        let zoomed = viewport.transform();
        for revision in 2..8 {
            surface.viewer_identity = Some((1, revision));
            surface.frame.as_mut().unwrap().content_sequence = revision;
            // Draw continuity also holds before the next input update.
            assert_eq!(
                viewport.live_transform(surface, Some(&capture)).zoom,
                zoomed.zoom
            );
            viewport.bind_live(surface, Some(&capture));
            viewport.synchronize_source(surface);
            assert_eq!(viewport.transform().pan_x, zoomed.pan_x);
            assert_eq!(viewport.transform().pan_y, zoomed.pan_y);
        }
        viewport.update::<()>(
            &wheel(1000.0),
            bounds,
            cursor,
            surface,
            Placement::Contain,
            None,
        );
        assert_eq!(viewport.zoom, 16.0);
        for _ in 0..3 {
            viewport.update::<()>(
                &wheel(-100.0),
                bounds,
                cursor,
                surface,
                Placement::Contain,
                None,
            );
            assert_eq!(
                (viewport.zoom, viewport.pan_x, viewport.pan_y),
                (1.0, 0.0, 0.0)
            );
        }
        viewport.update::<()>(
            &Event::Window(iced::window::Event::Unfocused),
            bounds,
            cursor,
            surface,
            Placement::Contain,
            None,
        );
        assert_plain_wheel_ignored(&mut viewport, surface);
        for mutation in 0..4 {
            viewport.zoom = 2.0;
            let mut changed = capture.clone();
            match mutation {
                0 => changed.identity.session += 1,
                1 => changed.sampled.x += 1,
                2 => changed.sourceextent.width += 1,
                _ => changed.preview = !changed.preview,
            }
            assert_eq!(viewport.live_transform(surface, Some(&changed)).zoom, 1.0);
            viewport.bind_live(surface, Some(&changed));
            viewport.synchronize_source(surface);
            assert_eq!(
                (viewport.zoom, viewport.pan_x, viewport.pan_y),
                (1.0, 0.0, 0.0)
            );
            viewport.bind_live(surface, Some(&capture));
            viewport.synchronize_source(surface);
        }
    }

    #[test]
    fn viewport_transform_is_local_to_one_presentation_source() {
        let mut viewport = ViewportOwner::default();
        assert!(
            viewport
                .synchronize_source(surface_for_content_session(1))
                .is_none()
        );
        viewport.zoom = 0.25;
        viewport.pan_x = 12.0;
        viewport.pan_y = -4.0;
        assert_eq!(
            viewport.transform_for(surface_for_content_session(1)).zoom,
            0.25
        );

        let reset = viewport.transform_for(surface_for_content_session(2));
        assert_eq!(reset.zoom, 1.0);
        assert_eq!((reset.pan_x, reset.pan_y), (0.0, 0.0));
        assert!(
            viewport
                .synchronize_source(surface_for_content_session(2))
                .is_none()
        );
        assert_eq!(viewport.content_session, Some((2, 0, 0)));
        assert_eq!(viewport.transform().zoom, 1.0);
    }

    #[test]
    fn pressed_pointer_continues_across_compatible_frames_and_cancels_on_a_changed_mapping() {
        let mut viewport = ViewportOwner::default();
        let mut surface = surface_for_content_session(1);
        let bounds = Rectangle::with_size(iced::Size::new(640.0, 480.0));
        let cursor = mouse::Cursor::Available(Point::new(32.0, 40.0));
        let gestures = std::cell::RefCell::new(Vec::new());
        let publish = |g: SurfaceGesture| {
            gestures.borrow_mut().push((g.kind, g.sample.pressed));
            shader::Action::<()>::capture()
        };
        let press = Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left));
        let motion = Event::Mouse(mouse::Event::CursorMoved {
            position: Point::new(32.0, 40.0),
        });
        let release = Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left));
        surface.viewer_identity = Some((1, 8));
        viewport.update(
            &press,
            bounds,
            cursor,
            surface,
            Placement::Contain,
            Some(&publish),
        );
        viewport.zoom = 2.0;
        surface.viewer_identity = Some((1, 9));
        viewport.rebind_pointer(surface, true);
        viewport.update(
            &motion,
            bounds,
            cursor,
            surface,
            Placement::Contain,
            Some(&publish),
        );
        assert!(viewport.pointer_active);
        assert_eq!(viewport.zoom, 2.0);
        viewport.update(
            &release,
            bounds,
            cursor,
            surface,
            Placement::Contain,
            Some(&publish),
        );
        assert!(!viewport.pointer_active);
        viewport.update(
            &press,
            bounds,
            cursor,
            surface,
            Placement::Contain,
            Some(&publish),
        );
        viewport.rebind_pointer(surface, false);
        viewport.update(
            &motion,
            bounds,
            cursor,
            surface,
            Placement::Contain,
            Some(&publish),
        );
        assert!(!viewport.pointer_active);
        use SurfaceGestureKind::{Cancel, Pointer};
        assert_eq!(
            *gestures.borrow(),
            [
                (Pointer, true),
                (Pointer, true),
                (Pointer, false),
                (Pointer, true),
                (Cancel, false)
            ]
        );
    }

    #[test]
    fn final_content_cells_keep_continuous_fractions_through_crop_pan_and_zoom() {
        let bounds = Rectangle {
            x: 40.0,
            y: 30.0,
            width: 640.0,
            height: 480.0,
        };
        let viewport = ViewportOwner {
            zoom: 0.5,
            pan_x: 10.0,
            pan_y: -5.0,
            content_session: surface_for_content_session(1).transform_identity(),
            ..ViewportOwner::default()
        };
        for crop in [None, Some([100, 60, 20, 10]), Some([7, 9, 1, 1])] {
            let surface = Surface {
                crop,
                ..surface_for_content_session(1)
            };
            let extent = surface.content_extent();
            let [crop_x, crop_y, _, _] = surface.content_region();
            let geometry = placement_geometry(
                Rectangle::with_size(bounds.size()),
                extent,
                Placement::Contain,
                viewport.transform(),
            )
            .unwrap();
            let mut previous = None;
            for fraction in [0.25, 0.75] {
                let content = Point::new(
                    extent.0 as f32 - 1.0 + fraction,
                    extent.1 as f32 - 1.0 + fraction,
                );
                let cursor = mouse::Cursor::Available(Point::new(
                    bounds.x + geometry.x + content.x / extent.0 as f32 * geometry.width,
                    bounds.y + geometry.y + content.y / extent.1 as f32 * geometry.height,
                ));
                let sample = viewport
                    .sample(bounds, cursor, surface, Placement::Contain, true)
                    .unwrap();
                assert!((sample.content_x - (crop_x as f32 + content.x)).abs() < 0.0001);
                assert!((sample.content_y - (crop_y as f32 + content.y)).abs() < 0.0001);
                if let Some((x, y)) = previous {
                    assert!(sample.content_x > x && sample.content_y > y);
                }
                previous = Some((sample.content_x, sample.content_y));
            }
            assert!(
                inverse_content_point(
                    geometry,
                    Point::new(geometry.x + geometry.width, geometry.y),
                    extent
                )
                .is_none()
            );
            assert!(
                inverse_content_point(
                    geometry,
                    Point::new(geometry.x, geometry.y + geometry.height),
                    extent
                )
                .is_none()
            );
        }
    }

    #[test]
    fn iced_batched_events_preserve_cursor_order_and_overlay_capture() {
        use iced_runtime::core;
        use std::{cell::RefCell, rc::Rc};
        type Observed = (core::Event, core::mouse::Cursor);

        use crate::test_support::Renderer as TestRenderer;

        struct Probe {
            overlay_events: Option<Rc<RefCell<Vec<Observed>>>>,
            size: core::Size,
            viewport: ViewportOwner,
            gestures: Rc<RefCell<Vec<SurfaceGesture>>>,
        }
        struct ModalProbe(Rc<RefCell<Vec<Observed>>>);

        impl core::Widget<Observed, iced::Theme, TestRenderer> for Probe {
            fn size(&self) -> core::Size<core::Length> {
                core::Size::new(
                    core::Length::Fixed(self.size.width),
                    core::Length::Fixed(self.size.height),
                )
            }
            fn layout(
                &mut self,
                _tree: &mut core::widget::Tree,
                _renderer: &TestRenderer,
                _limits: &core::layout::Limits,
            ) -> core::layout::Node {
                core::layout::Node::new(self.size)
            }
            fn draw(
                &self,
                _tree: &core::widget::Tree,
                _renderer: &mut TestRenderer,
                _theme: &iced::Theme,
                _style: &core::renderer::Style,
                _layout: core::Layout<'_>,
                _cursor: core::mouse::Cursor,
                _viewport: &core::Rectangle,
            ) {
            }
            fn update(
                &mut self,
                _tree: &mut core::widget::Tree,
                event: &core::Event,
                layout: core::Layout<'_>,
                cursor: core::mouse::Cursor,
                _renderer: &TestRenderer,
                shell: &mut core::Shell<'_, Observed>,
                _viewport: &core::Rectangle,
            ) {
                shell.publish((event.clone(), cursor));
                let publish = |gesture| {
                    self.gestures.borrow_mut().push(gesture);
                    shader::Action::<()>::capture()
                };
                let _ = self.viewport.update(
                    event,
                    layout.bounds(),
                    cursor,
                    surface_for_content_session(1),
                    Placement::Contain,
                    Some(&publish),
                );
            }
            fn overlay<'a>(
                &'a mut self,
                _tree: &'a mut core::widget::Tree,
                _layout: core::Layout<'a>,
                _renderer: &TestRenderer,
                _viewport: &core::Rectangle,
                _translation: core::Vector,
            ) -> Option<core::overlay::Element<'a, Observed, iced::Theme, TestRenderer>>
            {
                self.overlay_events
                    .as_ref()
                    .map(|events| core::overlay::Element::new(Box::new(ModalProbe(events.clone()))))
            }
        }
        impl core::Overlay<Observed, iced::Theme, TestRenderer> for ModalProbe {
            fn layout(
                &mut self,
                _renderer: &TestRenderer,
                _bounds: core::Size,
            ) -> core::layout::Node {
                core::layout::Node::new(core::Size::new(50.0, 100.0))
            }
            fn draw(
                &self,
                _renderer: &mut TestRenderer,
                _theme: &iced::Theme,
                _style: &core::renderer::Style,
                _layout: core::Layout<'_>,
                _cursor: core::mouse::Cursor,
            ) {
            }
            fn update(
                &mut self,
                event: &core::Event,
                layout: core::Layout<'_>,
                cursor: core::mouse::Cursor,
                _renderer: &TestRenderer,
                shell: &mut core::Shell<'_, Observed>,
            ) {
                self.0.borrow_mut().push((event.clone(), cursor));
                if matches!(
                    event,
                    core::Event::Mouse(core::mouse::Event::ButtonPressed(_))
                ) && cursor.is_over(layout.bounds())
                {
                    shell.capture_event();
                }
            }
            fn mouse_interaction(
                &self,
                layout: core::Layout<'_>,
                cursor: core::mouse::Cursor,
                _renderer: &TestRenderer,
            ) -> core::mouse::Interaction {
                if cursor.is_over(layout.bounds()) {
                    core::mouse::Interaction::Pointer
                } else {
                    core::mouse::Interaction::None
                }
            }
        }

        let first = Point::new(10.25, 20.5);
        let second = Point::new(80.75, 40.125);
        let first_cursor = mouse::Cursor::Available(first);
        let second_cursor = mouse::Cursor::Available(second);
        let unavailable = mouse::Cursor::Unavailable;
        let events = vec![
            (
                Event::Mouse(mouse::Event::CursorMoved { position: first }),
                first_cursor,
            ),
            (
                Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
                first_cursor,
            ),
            (
                Event::Mouse(mouse::Event::CursorMoved { position: second }),
                second_cursor,
            ),
            (
                Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
                second_cursor,
            ),
            (
                Event::Mouse(mouse::Event::CursorMoved { position: first }),
                unavailable,
            ),
            (
                Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
                unavailable,
            ),
        ];
        for modal in [false, true] {
            let observed_overlay = Rc::new(RefCell::new(Vec::new()));
            let root = core::Element::new(Probe {
                overlay_events: modal.then(|| observed_overlay.clone()),
                size: core::Size::new(100.0, 100.0),
                viewport: ViewportOwner::default(),
                gestures: Rc::default(),
            });
            let mut renderer = TestRenderer;
            let mut ui = iced_runtime::UserInterface::build(
                root,
                core::Size::new(100.0, 100.0),
                iced_runtime::user_interface::Cache::default(),
                &mut renderer,
            );
            let mut observed_base = Vec::new();
            let (_, statuses) = ui.update(
                &core::window::Headless,
                &core::shell::Waker::noop(),
                &events,
                second_cursor,
                &mut renderer,
                &mut observed_base,
            );
            if modal {
                assert_eq!(*observed_overlay.borrow(), events);
                assert_eq!(
                    observed_base,
                    vec![
                        (events[0].0.clone(), unavailable),
                        events[2].clone(),
                        events[3].clone(),
                        events[4].clone(),
                        events[5].clone(),
                    ]
                );
                assert_eq!(
                    statuses,
                    vec![
                        core::event::Status::Ignored,
                        core::event::Status::Captured,
                        core::event::Status::Ignored,
                        core::event::Status::Ignored,
                        core::event::Status::Ignored,
                        core::event::Status::Ignored
                    ]
                );
            } else {
                assert_eq!(observed_base, events);
                assert_eq!(statuses, vec![core::event::Status::Ignored; events.len()]);
            }
        }
        for (outer_scroll, inner_scroll) in [(220.0, 35.0), (217.25, 37.5)] {
            for modal in [false, true] {
                let gestures = Rc::new(RefCell::new(Vec::new()));
                let probe = core::Element::new(Probe {
                    overlay_events: modal.then(|| Rc::default()),
                    size: core::Size::new(640.0, 480.0),
                    viewport: ViewportOwner::default(),
                    gestures: gestures.clone(),
                });
                let inner = iced::widget::scrollable(probe).id("inner").height(300.0);
                let content =
                    iced::widget::column![iced::widget::space::vertical().height(200.0), inner,]
                        .spacing(0);
                let root = iced::widget::scrollable(content).id("outer").height(100.0);
                let mut renderer = TestRenderer;
                let mut ui = iced_runtime::UserInterface::build(
                    root,
                    core::Size::new(640.0, 100.0),
                    iced_runtime::user_interface::Cache::default(),
                    &mut renderer,
                );
                for (id, y) in [("outer", outer_scroll), ("inner", inner_scroll)] {
                    ui.operate(
                        &renderer,
                        &mut core::widget::operation::scrollable::scroll_to::<()>(
                            core::widget::Id::new(id),
                            core::widget::operation::scrollable::AbsoluteOffset {
                                x: None,
                                y: Some(y),
                            },
                        ),
                    );
                }
                let mut observed = Vec::new();
                let _ = ui.update(
                    &core::window::Headless,
                    &core::shell::Waker::noop(),
                    &events,
                    second_cursor,
                    &mut renderer,
                    &mut observed,
                );
                // Scrollable rounds each physical translation independently;
                // the event's remaining fractional coordinates stay untouched.
                let translation =
                    core::Vector::new(0.0, outer_scroll.round() + inner_scroll.round());
                let expected_events = if modal {
                    vec![
                        (events[0].0.clone(), unavailable),
                        events[2].clone(),
                        events[3].clone(),
                        events[4].clone(),
                        events[5].clone(),
                    ]
                } else {
                    events.clone()
                };
                assert_eq!(
                    observed,
                    expected_events
                        .into_iter()
                        .map(|(event, cursor)| (event, cursor + translation))
                        .collect::<Vec<_>>()
                );
                let gestures = gestures.borrow();
                let expected = if modal {
                    vec![second]
                } else {
                    vec![first, first, second, second]
                };
                assert_eq!(gestures.len(), expected.len());
                for (gesture, raw) in gestures.iter().zip(expected) {
                    assert_eq!(gesture.sample.content_x, raw.x);
                    assert_eq!(gesture.sample.content_y, raw.y + translation.y - 200.0);
                }
            }
        }
    }

    #[test]
    fn event_time_cursor_keeps_fractional_motion_and_button_order() {
        let mut viewport = ViewportOwner::default();
        let surface = surface_for_content_session(1);
        let bounds = Rectangle::with_size(iced::Size::new(640.0, 480.0));
        let captured = std::cell::RefCell::new(Vec::new());
        let publish = |gesture| {
            captured.borrow_mut().push(gesture);
            shader::Action::<()>::capture()
        };
        let first = Point::new(10.25, 20.5);
        let second = Point::new(30.75, 40.125);
        for (event, position) in [
            (
                Event::Mouse(mouse::Event::CursorMoved { position: first }),
                first,
            ),
            (
                Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
                first,
            ),
            (
                Event::Mouse(mouse::Event::CursorMoved { position: second }),
                second,
            ),
            (
                Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)),
                second,
            ),
        ] {
            let _ = viewport.update(
                &event,
                bounds,
                mouse::Cursor::Available(position),
                surface,
                Placement::Contain,
                Some(&publish),
            );
        }
        let gestures = captured.borrow();
        assert_eq!(gestures.len(), 4);
        assert_eq!(gestures[1].sample.content_x, first.x);
        assert_eq!(gestures[1].sample.content_y, first.y);
        assert_eq!(gestures[2].sample.content_x, second.x);
        assert_eq!(gestures[2].sample.content_y, second.y);
        assert!(gestures[1].sample.pressed && gestures[2].sample.pressed);
        assert!(!gestures[3].sample.pressed);
        drop(gestures);
        captured.borrow_mut().clear();
        let _ = viewport.update(
            &Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
            bounds,
            mouse::Cursor::Unavailable,
            surface,
            Placement::Contain,
            Some(&publish),
        );
        assert!(captured.borrow().is_empty());
        assert!(!viewport.pointer_active);
        for cursor in [mouse::Cursor::Unavailable, mouse::Cursor::Levitating(first)] {
            let _ = viewport.update(
                &Event::Mouse(mouse::Event::CursorMoved { position: first }),
                bounds,
                cursor,
                surface,
                Placement::Contain,
                Some(&publish),
            );
            assert!(captured.borrow().is_empty());
        }

        let _ = viewport.update(
            &Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Right)),
            bounds,
            mouse::Cursor::Available(first),
            surface,
            Placement::Contain,
            Some(&publish),
        );
        let raw_window_position = Point::new(1.0, 2.0);
        let motion = Event::Mouse(mouse::Event::CursorMoved {
            position: raw_window_position,
        });
        let _ = viewport.update(
            &motion,
            bounds,
            mouse::Cursor::Levitating(second),
            surface,
            Placement::Contain,
            Some(&publish),
        );
        assert_eq!(viewport.pan_origin, Some(first));
        let _ = viewport.update(
            &motion,
            bounds,
            mouse::Cursor::Available(second),
            surface,
            Placement::Contain,
            Some(&publish),
        );
        assert_eq!(
            (viewport.pan_x, viewport.pan_y),
            (second.x - first.x, second.y - first.y)
        );
        let _ = viewport.update(
            &Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Right)),
            bounds,
            mouse::Cursor::Unavailable,
            surface,
            Placement::Contain,
            Some(&publish),
        );
        assert!(viewport.pan_origin.is_none());
        let camera = (viewport.zoom, viewport.pan_x, viewport.pan_y);
        let send = |event, viewport: &mut ViewportOwner| {
            viewport.update(
                &event,
                bounds,
                mouse::Cursor::Available(second),
                surface,
                Placement::Contain,
                Some(&publish),
            )
        };
        for button in [mouse::Button::Left, mouse::Button::Right] {
            let _ = send(
                Event::Mouse(mouse::Event::ButtonPressed(button)),
                &mut viewport,
            );
        }
        captured.borrow_mut().clear();
        for _ in 0..2 {
            let _ = send(
                Event::Touch(iced::touch::Event::FingerLost {
                    id: iced::touch::Finger(0),
                    position: Point::ORIGIN,
                }),
                &mut viewport,
            );
        }
        let terminal = captured.borrow();
        assert_eq!(terminal.len(), 1);
        assert_eq!(terminal[0].kind, SurfaceGestureKind::Cancel);
        assert!(!terminal[0].sample.pressed);
        drop(terminal);
        assert!(
            viewport.pan_origin.is_none()
                && !viewport.pointer_active
                && viewport.last_pointer_sample.is_none()
        );
        let _ = send(motion, &mut viewport);
        assert_eq!((viewport.zoom, viewport.pan_x, viewport.pan_y), camera);
        assert_eq!(
            captured.borrow().last().unwrap().kind,
            SurfaceGestureKind::Viewport
        );
    }

    #[test]
    fn captured_release_outside_surface_uses_last_valid_sample_once() {
        let sample = SurfaceSample {
            width: 640,
            height: 480,
            x: 120,
            y: 80,
            content_x: 60.0,
            content_y: 40.0,
            pressed: true,
        };
        let mut viewport = ViewportOwner {
            pointer_active: true,
            last_pointer_sample: Some(sample),
            ..ViewportOwner::default()
        };
        let end = viewport.finish_pointer(None).expect("local end");
        assert_eq!(end.kind, SurfaceGestureKind::End);
        assert_eq!(end.sample.content_x, sample.content_x);
        assert_eq!(end.sample.content_y, sample.content_y);
        assert!(!end.sample.pressed);
        assert!(viewport.finish_pointer(None).is_none());
    }

    #[test]
    fn captured_content_session_replacement_cancels_once() {
        let sample = SurfaceSample {
            width: 640,
            height: 480,
            x: 120,
            y: 80,
            content_x: 60.0,
            content_y: 40.0,
            pressed: true,
        };
        let mut viewport = ViewportOwner::default();
        assert!(
            viewport
                .synchronize_source(surface_for_content_session(1))
                .is_none()
        );
        viewport.pointer_active = true;
        viewport.last_pointer_sample = Some(sample);
        let cancel = viewport
            .synchronize_source(surface_for_content_session(2))
            .expect("local cancellation");
        assert_eq!(cancel.kind, SurfaceGestureKind::Cancel);
        assert!(!cancel.sample.pressed);
        assert!(
            viewport
                .synchronize_source(surface_for_content_session(2))
                .is_none()
        );
    }

    #[test]
    fn content_geometry_samples_only_the_completed_high_water_rectangle() {
        let surface = Surface {
            high: 1,
            low: 2,
            width: 1_280,
            height: 720,
            frame: Some(frame_ready(1, 2, 3, 640, 360)),
            crop: None,
            display_extent: None,
            viewer_identity: None,
            fit_revision: 0,
        };
        let bounds = Rectangle::with_size(iced::Size::new(640.0, 360.0));
        let key = geometry_key(surface, bounds, Placement::Contain, ViewTransform::FIT).unwrap();
        assert_eq!(key.uv_scale, [0.5, 0.5]);
    }

    #[test]
    fn stored_crop_changes_sampling_without_replacing_the_native_frame() {
        let full = surface_for_content_session(1);
        let cropped = Surface {
            crop: Some([80, 60, 480, 360]),
            ..full
        };
        let bounds = Rectangle::with_size(iced::Size::new(1000.0, 700.0));
        let transform = ViewTransform::FIT;
        let key = geometry_key(cropped, bounds, Placement::Contain, transform).unwrap();
        assert_eq!(cropped.frame, full.frame);
        assert_eq!(key.uv_offset, [0.125, 0.125]);
        assert_eq!(key.uv_scale, [0.75, 0.75]);
        assert_ne!(
            key,
            geometry_key(full, bounds, Placement::Contain, transform).unwrap()
        );
        let mut state = ViewportOwner::default();
        let selected = Surface {
            viewer_identity: Some((9, 2)),
            ..full
        };
        state.synchronize_source(selected);
        state.zoom = 2.0;
        state.pan_x = 17.0;
        let upscale = Surface {
            frame: Some(frame_ready(5, 99, 88, 2560, 1920)),
            ..selected
        };
        assert_eq!(state.transform_for(upscale).zoom, 2.0);
        assert_eq!(state.transform_for(upscale).pan_x, 17.0);
        assert_eq!(
            state
                .transform_for(Surface {
                    fit_revision: 1,
                    ..upscale
                })
                .zoom,
            1.0
        );
        assert_eq!(
            state
                .transform_for(Surface {
                    viewer_identity: Some((9, 3)),
                    ..upscale
                })
                .zoom,
            1.0
        );
    }

    #[test]
    fn square_wide_and_tall_products_fit_actual_remaining_space() {
        let bounds = Rectangle {
            x: 31.0,
            y: 47.0,
            width: 913.0,
            height: 517.0,
        };
        for content in [(512, 512), (768, 384), (192, 384)] {
            let geometry =
                placement_geometry(bounds, content, Placement::Contain, ViewTransform::FIT)
                    .unwrap();
            assert!((geometry.x + geometry.width * 0.5 - bounds.center().x).abs() < 0.001);
            assert!((geometry.y + geometry.height * 0.5 - bounds.center().y).abs() < 0.001);
            assert!(geometry.width <= bounds.width && geometry.height <= bounds.height);
            assert!(
                (geometry.width - bounds.width).abs() < 0.001
                    || (geometry.height - bounds.height).abs() < 0.001
            );
            assert!(
                (geometry.width / geometry.height - content.0 as f32 / content.1 as f32).abs()
                    < 0.001
            );
        }
    }

    #[test]
    fn contain_and_gallery_share_forward_and_inverse_geometry() {
        let bounds = Rectangle {
            x: 0.0,
            y: 0.0,
            width: 100.0,
            height: 100.0,
        };
        let transform = ViewTransform::FIT;
        let contain =
            placement_geometry(bounds, (200, 100), Placement::Contain, transform).unwrap();
        assert_eq!(
            contain,
            PlacementGeometry {
                x: 0.0,
                y: 25.0,
                width: 100.0,
                height: 50.0,
            }
        );
        assert_eq!(
            inverse_content_point(contain, Point::new(50.0, 50.0), (200, 100)),
            Some((100.0, 50.0))
        );
        assert!(inverse_content_point(contain, Point::new(50.0, 10.0), (200, 100)).is_none());

        let gallery = placement_geometry(
            bounds,
            (80, 60),
            Placement::GalleryGrid {
                first_row: 0,
                featured: None,
                columns: 4,
                rows: 3,
                row_capacity: 3,
                row_origin: 0,
            },
            ViewTransform {
                zoom: 4.0,
                pan_x: 20.0,
                pan_y: -10.0,
            },
        )
        .unwrap();
        assert_eq!(
            gallery,
            PlacementGeometry {
                x: 0.0,
                y: 0.0,
                width: 100.0,
                height: 75.0,
            }
        );
        assert_eq!(
            inverse_content_point(gallery, Point::new(75.0, 50.0), (80, 60)),
            Some((60.0, 40.0))
        );
    }

    #[test]
    fn contain_maps_full_square_and_non_square_frames_in_every_workspace_ratio() {
        let frames = [(640, 640), (640, 360), (480, 640)];
        for aspect in crate::generated::WORKSPACE_ASPECT_RATIO_VALUES
            .iter()
            .copied()
        {
            let (width, height) = crate::view::aspect_ratio::extent_for_width(800.0, aspect);
            let bounds = Rectangle {
                x: 0.0,
                y: 0.0,
                width,
                height,
            };
            for content in frames {
                let geometry =
                    placement_geometry(bounds, content, Placement::Contain, ViewTransform::FIT)
                        .unwrap();
                assert!(geometry.width <= bounds.width && geometry.height <= bounds.height);
                assert!(
                    (geometry.width / geometry.height - content.0 as f32 / content.1 as f32).abs()
                        < 0.000_1
                );
                assert_eq!(
                    inverse_content_point(geometry, Point::new(geometry.x, geometry.y), content,),
                    Some((0.0, 0.0))
                );
                let edge = inverse_content_point(
                    geometry,
                    Point::new(
                        geometry.x + geometry.width - 0.001,
                        geometry.y + geometry.height - 0.001,
                    ),
                    content,
                )
                .unwrap();
                assert!(edge.0 > (content.0 - 1) as f32 && edge.0 <= content.0 as f32);
                assert!(edge.1 > (content.1 - 1) as f32 && edge.1 <= content.1 as f32);
            }
        }
    }

    #[test]
    fn gallery_scale_and_hit_boundaries_agree_after_fractional_scroll_and_dpi() {
        for dpi in [1.0, 1.5, 2.0] {
            let bounds = Rectangle {
                x: 15.0 * dpi,
                y: -37.25 * dpi,
                width: 600.0 * dpi,
                height: 450.0 * dpi,
            };
            let geometry = placement_geometry(
                bounds,
                (400, 400),
                Placement::GalleryGrid {
                    first_row: 0,
                    featured: None,
                    columns: 4,
                    rows: 4,
                    row_capacity: 4,
                    row_origin: 0,
                },
                ViewTransform::FIT,
            )
            .unwrap();
            let scale = geometry.width / 400.0;
            assert!((scale - geometry.height / 400.0).abs() < 0.0001);
            let cell_edge = Point::new(geometry.x + 100.0 * scale, geometry.y + 100.0 * scale);
            assert_eq!(
                inverse_content_point(geometry, cell_edge, (400, 400)),
                Some((100.0, 100.0))
            );
            assert_eq!(
                inverse_content_point(
                    geometry,
                    Point::new(cell_edge.x - scale * 0.5, cell_edge.y - scale * 0.5),
                    (400, 400)
                ),
                Some((99.5, 99.5))
            );
            assert!(
                inverse_content_point(
                    geometry,
                    Point::new(geometry.x + geometry.width, geometry.y),
                    (400, 400)
                )
                .is_none()
            );
            assert!(
                inverse_content_point(
                    geometry,
                    Point::new(geometry.x, geometry.y + geometry.height),
                    (400, 400)
                )
                .is_none()
            );
        }
        assert!(
            placement_geometry(
                Rectangle {
                    width: 100.0,
                    height: 100.0,
                    ..Rectangle::default()
                },
                (64, 64),
                Placement::GalleryGrid {
                    first_row: 0,
                    featured: None,
                    columns: 2,
                    rows: 1,
                    row_capacity: 1,
                    row_origin: 0,
                },
                ViewTransform::FIT
            )
            .is_none()
        );
    }

    #[test]
    fn translated_gallery_bounds_preserve_uvs_when_the_gpu_viewport_is_clipped() {
        let mut surface = surface_for_content_session(1);
        surface.width = 400;
        surface.height = 500;
        surface.frame = Some(frame_ready(1, 41, 51, 400, 500));
        let placement = Placement::GalleryGrid {
            columns: 4,
            rows: 5,
            row_capacity: 5,
            row_origin: 0,
            first_row: 2,
            featured: None,
        };
        for scale in [1.0, 1.5, 2.0] {
            // These are the bounds supplied by Iced after its scroll transform,
            // not the shader widget's original document-space layout.
            let translated = physical_bounds(
                Rectangle {
                    x: 30.0,
                    y: -37.25,
                    width: 600.0,
                    height: 750.0,
                },
                scale,
            );
            let key = geometry_key(surface, translated, placement, ViewTransform::FIT).unwrap();
            let image = key.image;
            let clip = physical_bounds(
                Rectangle {
                    x: 30.0,
                    y: 0.0,
                    width: 600.0,
                    height: 500.0,
                },
                scale,
            );
            let visible = image.intersection(&clip).unwrap();
            assert_eq!(visible.y, 0.0);
            assert!(image.y < 0.0);
            let uv_y = (visible.y - image.y) / image.height;
            assert!((uv_y - 37.25 / 750.0).abs() < 0.00001);
            let point =
                inverse_content_point(image, Point::new(visible.x, visible.y), (400, 500)).unwrap();
            assert_eq!(point.0, 0.0);
            assert!((point.1 - 37.25 / 1.5).abs() < 0.0001);
            assert!(
                placement_geometry(translated, (400, 400), placement, ViewTransform::FIT,)
                    .is_none()
            );
        }
    }

    #[test]
    fn circular_gallery_geometry_maps_two_source_spans_without_stretching_cells() {
        let mut surface = surface_for_content_session(1);
        surface.width = 400;
        surface.height = 800;
        surface.frame = Some(frame_ready(1, 41, 51, 400, 800));
        let placement = Placement::GalleryGrid {
            columns: 4,
            rows: 5,
            row_capacity: 8,
            row_origin: 7,
            first_row: 7,
            featured: None,
        };
        let bounds = Rectangle {
            x: 0.0,
            y: -37.5,
            width: 600.0,
            height: 700.0,
        };
        let key = geometry_key(surface, bounds, placement, ViewTransform::FIT).unwrap();
        let geometry = key.image;
        assert_eq!(geometry.height, 750.0);
        assert_eq!(
            placement.logical_extent(surface.content_extent()),
            (400, 500)
        );
        assert_eq!(key.atlas, [8, 7]);
        // One row before wrap, followed by four rows at the allocation start.
        let source_rows: Vec<_> = (0..5)
            .map(|row| (key.atlas[1] + row) % key.atlas[0])
            .collect();
        assert_eq!(source_rows, [7, 0, 1, 2, 3]);
        assert_eq!(
            inverse_content_point(
                geometry,
                Point::new(150.0, 262.5),
                placement.logical_extent(surface.content_extent())
            ),
            Some((100.0, 200.0))
        );
    }

    #[test]
    fn resize_changes_only_uniform_geometry_for_one_import_identity() {
        let surface = surface_for_content_session(1);
        let transform = ViewTransform::FIT;
        let placement = Placement::GalleryGrid {
            first_row: 0,
            featured: None,
            columns: 4,
            rows: 3,
            row_capacity: 3,
            row_origin: 0,
        };
        let first = geometry_key(
            surface,
            Rectangle {
                width: 400.0,
                height: 300.0,
                ..Rectangle::default()
            },
            placement,
            transform,
        )
        .unwrap();
        let resized = geometry_key(
            surface,
            Rectangle {
                width: 800.0,
                height: 600.0,
                ..Rectangle::default()
            },
            placement,
            transform,
        )
        .unwrap();
        assert!(same_allocation(surface, surface));
        assert_ne!(first, resized);
        assert!(first.atlas[0] > 0);
        assert_eq!(first.grid, [4, 3]);
        let contain = geometry_key(
            surface,
            Rectangle {
                width: 400.0,
                height: 300.0,
                ..Rectangle::default()
            },
            Placement::Contain,
            transform,
        )
        .unwrap();
        assert_eq!(contain.atlas, [0, 0]);
        assert_eq!(contain.grid, [0, 0]);
    }
}

#[cfg(test)]
mod handle_tests {
    use super::*;

    #[test]
    fn scaled_axes_and_sampled_origins_preserve_their_coordinate_units() {
        assert_eq!(
            output_scale(
                &VisualExtent {
                    width: 30,
                    height: 40
                },
                &VisualExtent {
                    width: 90,
                    height: 60
                }
            ),
            [3.0, 1.5]
        );
        let sampled = VisualRegion {
            x: 1 << 24,
            y: 11,
            width: 80,
            height: 60,
        };
        let region = VisualRegion {
            x: sampled.x + 1,
            y: 18,
            width: 10,
            height: 6,
        };
        assert_eq!(sampled_origin(&region, &sampled, |v| v), (1, 7));
        assert_eq!(sampled_origin(&region, &sampled, |v| v as f32), (0.0, 7.0));
    }

    #[test]
    fn eight_handles_anchor_the_opposing_boundary_and_moving_preserves_size() {
        let capture = crate::view_model::test_support::screen_editing().capture;
        let rect = capture.committed.clone();
        let bounds = Rectangle {
            x: rect.x as f32,
            y: rect.y as f32,
            width: rect.width as f32,
            height: rect.height as f32,
        };
        for handle in HANDLES.into_iter().chain([MOVE]) {
            assert_eq!(Handle::hit(bounds, handle.point(bounds)), Some(handle));
            let adjusted = |delta| {
                handle.bounded_region(&rect, &capture.sourceextent, &capture.maximumcrop, delta)
            };
            let result = adjusted((17, -9));
            let left = if handle.0 == Near || handle == MOVE {
                17
            } else {
                0
            };
            let right = if handle.0 == Far || handle == MOVE {
                17
            } else {
                0
            };
            let top = if handle.1 == Near || handle == MOVE {
                9
            } else {
                0
            };
            let bottom = if handle.1 == Far || handle == MOVE {
                9
            } else {
                0
            };
            assert_eq!((result.x, result.y), (rect.x + left, rect.y - top));
            assert_eq!(
                (result.x + result.width, result.y + result.height),
                (rect.x + rect.width + right, rect.y + rect.height - bottom)
            );
            assert_eq!(adjusted((0, 0)), rect);
            for extreme in [(-10, i64::from(u32::MAX)), (i64::from(u32::MAX), -10)] {
                let result = adjusted(extreme);
                assert!(crate::presentation_surface::metadata::valid_region(
                    &result,
                    &capture.sourceextent
                ));
                assert!(
                    result.width <= capture.maximumcrop.width
                        && result.height <= capture.maximumcrop.height
                );
            }
        }
        assert_eq!(
            Near.adjust(false, u32::MAX - 10, 10, u32::MAX, 100, 900),
            (u32::MAX - 1, 1)
        );
        assert_eq!(Far.adjust(false, 20, 10, u32::MAX, u32::MAX, -900), (20, 1));
        assert_eq!(
            Middle.adjust(true, 8, 10, u32::MAX, 100, i64::from(u32::MAX)),
            (u32::MAX - 10, 10)
        );
    }
}
