use iced::widget::shader;
use iced::{Event, Rectangle, mouse};
/// Gallery identity, card placement and mapping between atlas and screen coordinates.
pub(crate) mod gallery;
/// Viewport transforms, crop handles and pointer sampling for displayed images.
pub(crate) mod geometry;
/// Display-aligned captions, overlays and collision handling for published content.
pub(crate) mod labels;
/// Publication metadata validation, pairing and retirement for display consumers.
pub(crate) mod metadata;
/// Optional GPU readback diagnostics for sampled presentations.
pub(crate) mod pixel_trace;
/// WebGPU drawing and lifetime management for imported workspace frames.
mod renderer;

pub(crate) use labels::GalleryContent;

#[cfg(test)]
use geometry::ViewTransform;
pub(crate) use geometry::{
    Placement, SurfaceSample, ViewportOwner, physical_bounds, source_boundary,
};
use geometry::{PlacementGeometry, placement_geometry};
pub use geometry::{SurfaceGesture, SurfaceGestureKind};
#[cfg(test)]
use renderer::ImagePublication;
pub(crate) use renderer::annotation_input_epoch;
#[cfg(any(target_arch = "wasm32", test))]
pub use renderer::subscription;
#[cfg(any(target_arch = "wasm32", test))]
pub(crate) use renderer::surface_trace_fields;
pub(crate) use renderer::{
    AnnotationContent, DetailContent, ExploreDisplay, Primitive, accept_publication,
    annotation_draw_matches, begin_capacity_acceptance, capacity_acceptance_slots, complete_sample,
    discard_sample, drawable_annotation, drawable_prediction, drawable_validation,
    drawn_annotation, drawn_detail, drawn_live, drawn_live_geometry, drawn_viewer_source,
    end_capacity_acceptance, explore_annotation_request, explore_display, has_live_read,
    initialize_diagnostics, invalidate_drawn_slot, matches_drawn_preview,
    publication_admission_blocked, reconcile_completed, release, release_capacity_sample,
    reset_reconstruction_probe, retained_surface, retire_destination, retire_publication,
    retire_samples, same_allocation, trace_atlas_stage, trace_surface, viewer_annotation_request,
    withdraw_samples,
};
pub use renderer::{FrameReady, Notification, Withdrawal};
use renderer::{PendingImage, SAMPLE_CAPACITY, SampleRead, copy_completed, trace_gallery_source};
#[cfg(test)]
pub(crate) use renderer::{
    TestRendererCleanup, assert_released_once, assert_releases, authorize_draw, clear_drawn_detail,
    record_drawn_detail, record_workspace_draw, reset_test_releases, test_sample_read,
    was_released,
};
#[cfg(target_arch = "wasm32")]
pub(crate) use renderer::{
    emit_surface_trace, gallery_trace_fields, set_workspace_receipt_peer, surface_trace_enabled,
};

/// Presentation allocation and desired content geometry carried by the workspace.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Surface {
    /// Upper identifier word of the backing arena.
    pub high: u64,
    /// Lower identifier word of the backing arena.
    pub low: u64,
    /// Allocated texture width in pixels, potentially larger than current content.
    pub width: u32,
    /// Allocated texture height in pixels, including unused capacity.
    pub height: u32,
    /// Desired publication identity and geometry, with external reads separately authorized by
    /// acceptance and SampleRead.
    pub frame: Option<FrameReady>,
    /// Optional source pixel rectangle given as left, top, width and height.
    pub crop: Option<[u32; 4]>,
    /// Optional dimensions supplying the intended display aspect ratio.
    pub display_extent: Option<(u32, u32)>,
    /// Session and image identity used to preserve the viewer transform.
    pub viewer_identity: Option<(u64, u64)>,
    /// Version that invalidates a previous fit for the same viewer.
    pub fit_revision: u64,
}

// A presentation arena is identified independently of its current frame and placement.
impl From<Surface> for (u64, u64) {
    /// Extract the arena identity independently of frame and placement.
    fn from(surface: Surface) -> Self {
        (surface.high, surface.low)
    }
}

impl Surface {
    /// Construct an unbound surface with zero dimensions and no frame.
    pub(crate) fn empty() -> Self {
        Self {
            high: 0,
            low: 0,
            width: 0,
            height: 0,
            frame: None,
            crop: None,
            display_extent: None,
            viewer_identity: None,
            fit_revision: 0,
        }
    }

    /// Use a nonempty crop contained in the current content or fall back to the full region.
    pub(crate) fn content_region(self) -> [u32; 4] {
        let (width, height) = self.frame.map_or((self.width, self.height), |frame| {
            (frame.content_width, frame.content_height)
        });
        self.crop
            .filter(|[x, y, w, h]| {
                *w != 0
                    && *h != 0
                    && x.checked_add(*w).is_some_and(|end| end <= width)
                    && y.checked_add(*h).is_some_and(|end| end <= height)
            })
            .unwrap_or([0, 0, width, height])
    }

    /// Fit the display aspect inside the supplied rectangle without applying interactive zoom.
    pub(crate) fn fitted_bounds(self, bounds: Rectangle) -> Option<Rectangle> {
        placement_geometry(
            bounds,
            self.display_extent(),
            Placement::Fitted,
            geometry::ViewTransform::FIT,
        )
    }

    /// Select a valid display override or the sampled content dimensions.
    pub(crate) fn display_extent(self) -> (u32, u32) {
        self.display_aspect()
            .unwrap_or_else(|| self.content_extent())
    }

    /// Accept an aspect override only when both dimensions are positive.
    fn display_aspect(self) -> Option<(u32, u32)> {
        self.display_extent.filter(|(w, h)| *w != 0 && *h != 0)
    }

    /// Select original content cropping and aspect or restore the full native display dimensions.
    pub(crate) fn configure_original(
        &mut self,
        frame: &crate::generated::VisualFrame,
        native: &crate::generated::VisualFrame,
        original: bool,
    ) {
        self.crop = original.then_some([
            frame.content.x,
            frame.content.y,
            frame.content.width,
            frame.content.height,
        ]);
        self.display_extent = Some(if original {
            (frame.sourceextent.width, frame.sourceextent.height)
        } else {
            (native.extent.width, native.extent.height)
        });
    }

    /// Build an annotation import for the current crop with a display-proportioned target bounded
    /// by its pixels.
    pub(crate) fn annotation_request(
        self,
        frame: &crate::generated::VisualFrame,
    ) -> crate::generated::AnnotationOpen {
        let [x, y, width, height] = self.content_region();
        let (aspect_width, aspect_height) = self.display_extent();
        let scale = (f64::from(width) / f64::from(aspect_width))
            .min(f64::from(height) / f64::from(aspect_height));
        crate::generated::AnnotationOpen {
            learningprofile: String::new(),
            source: frame.clone(),
            crop: crate::generated::VisualRegion {
                x,
                y,
                width,
                height,
            },
            target: crate::generated::VisualExtent {
                width: (f64::from(aspect_width) * scale)
                    .round()
                    .clamp(1.0, f64::from(width)) as u32,
                height: (f64::from(aspect_height) * scale)
                    .round()
                    .clamp(1.0, f64::from(height)) as u32,
            },
        }
    }

    /// Return the width and height of the validated sampling region.
    fn content_extent(self) -> (u32, u32) {
        let [_, _, width, height] = self.content_region();
        (width, height)
    }

    /// Combine viewer or frame identity with the fit revision for viewport reuse.
    fn transform_identity(self) -> Option<(u64, u64, u64)> {
        self.viewer_identity
            .or_else(|| self.frame.map(|frame| (frame.content_session, 0)))
            .map(|(session, image)| (session, image, self.fit_revision))
    }
    /// Require a nonzero arena identifier and positive allocation dimensions.
    pub fn valid(self) -> bool {
        (self.high != 0 || self.low != 0) && self.width != 0 && self.height != 0
    }
}

/// The composing widget owns the use of its image independently of its observer ID.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Role {
    /// Compose an annotation image with its drawn input epoch.
    Annotation,
    /// Present a viewer image with interactive viewport state.
    Viewer,
    /// Draw supporting content outside the primary editor and viewer roles.
    Auxiliary,
}

/// Iced shader program coupling a surface with its viewport, presentation role and input routing.
#[derive(Clone)]
pub(crate) struct Program<Message> {
    /// Live capture geometry used to retain compatible viewport transforms.
    pub live_capture: Option<crate::generated::LiveFrameGeometry>,
    /// Whether to observe frame submissions for an FPS readout.
    pub show_fps: bool,
    /// Optional native workspace input binding.
    pub input: Option<crate::workspace_input::Binding>,
    /// Allocation and requested frame supplied to the renderer.
    pub surface: Surface,
    /// Convert a gesture and its triggering Iced event into an application message.
    pub publish: Option<fn(SurfaceGesture, &Event) -> Message>,
    /// Optional local gesture handler taking precedence over the event publisher.
    pub local: Option<std::sync::Arc<dyn Fn(SurfaceGesture) -> Option<Message> + Send + Sync>>,
    /// Policy for fitting or tiling content within the widget.
    pub placement: Placement,
    /// Compositing purpose that selects annotation-specific input handling.
    pub role: Role,
    /// Stable control name associated with this draw.
    pub control_id: &'static str,
}

impl<Message> Program<Message> {
    /// Use the renderer's annotation viewport for editing and the configured surface otherwise.
    fn viewport_surface(&self) -> Surface {
        if self.role == Role::Annotation {
            return renderer::annotation_viewport(self.surface);
        }
        self.surface
    }
}

impl<Message> shader::Program<Message> for Program<Message> {
    /// Retained gesture, gallery and measurement state of this widget instance.
    type State = WorkspaceViewport;
    /// Deferred WebGPU work emitted by the shader program.
    type Primitive = Primitive;

    /// Construct an unprepared draw with the current transform and optional submission observer.
    fn draw(
        &self,
        state: &Self::State,
        _cursor: iced::mouse::Cursor,
        _bounds: Rectangle,
    ) -> Self::Primitive {
        Primitive {
            prepared_slot: Primitive::UNPREPARED.into(),
            submission: state
                .fps
                .as_ref()
                .filter(|_| self.show_fps)
                .map(crate::workspace_fps::Meter::observer),
            surface: self.surface,
            transform: state
                .viewport
                .live_transform(self.viewport_surface(), self.live_capture.as_ref()),
            placement: self.placement,
            card_rgba: state.card_rgba.get(),
            role: self.role,
            control_id: self.control_id,
        }
    }

    /// Update capture and viewport gestures, releasing active input when switching to fitted
    /// display.
    fn update(
        &self,
        state: &mut Self::State,
        event: &Event,
        bounds: Rectangle,
        cursor: mouse::Cursor,
    ) -> Option<shader::Action<Message>> {
        crate::workspace_fps::Meter::update(&mut state.fps, self.show_fps, event);
        let surface = self.viewport_surface();
        state
            .viewport
            .bind_live(surface, self.live_capture.as_ref());
        if self.placement == Placement::Fitted {
            // A widget tree can survive the change from viewer to picker.
            // Dropping an outstanding native press sends its terminal Cancel.
            state.input = Default::default();
            state.viewport.release_input();
            return None;
        }
        let dispatch = |gesture| {
            let message = self.local.as_ref().map_or_else(
                || self.publish.map(|publish| publish(gesture, event)),
                |local| local(gesture),
            );
            message.map_or_else(
                || {
                    if gesture.kind == SurfaceGestureKind::Cancel {
                        shader::Action::request_redraw()
                    } else {
                        shader::Action::capture()
                    }
                },
                shader::Action::publish,
            )
        };
        if let Some(input) = &self.input {
            let point = if matches!(
                event,
                Event::Window(iced::window::Event::RedrawRequested(_))
            ) {
                None
            } else {
                state
                    .viewport
                    .sample(bounds, cursor, surface, self.placement, false)
                    .map(|sample| crate::generated::WorkspacePoint {
                        x: sample.content_x,
                        y: sample.content_y,
                    })
            };
            let binding = if self.role == Role::Annotation {
                input.for_drawn_annotation(renderer::annotation_input_epoch(Some(surface)))
            } else {
                input.clone()
            };
            state.input.event(&binding, event, bounds, cursor, point);
        }
        state.viewport.update(
            event,
            bounds,
            cursor,
            surface,
            self.placement,
            (self.publish.is_some() || self.local.is_some())
                .then_some(&dispatch as &dyn Fn(SurfaceGesture) -> shader::Action<Message>),
        )
    }

    /// Choose pointer feedback for gallery hits, fitted views and active panning.
    fn mouse_interaction(
        &self,
        state: &Self::State,
        bounds: Rectangle,
        cursor: mouse::Cursor,
    ) -> mouse::Interaction {
        if self.placement == Placement::Fitted {
            return mouse::Interaction::default();
        }
        if matches!(self.placement, Placement::GalleryGrid { .. }) {
            return if state
                .viewport
                .sample(bounds, cursor, self.surface, self.placement, false)
                .is_some()
            {
                mouse::Interaction::Pointer
            } else {
                mouse::Interaction::default()
            };
        }
        if state.viewport.pan_origin.is_some() {
            mouse::Interaction::Grabbing
        } else if cursor.is_over(bounds) {
            mouse::Interaction::Grab
        } else {
            mouse::Interaction::default()
        }
    }
}

/// Widget-local state preserved across workspace redraws.
#[derive(Default)]
pub(crate) struct WorkspaceViewport {
    /// Owner of pan, zoom and active pointer state.
    viewport: ViewportOwner,
    /// Packed gallery background color shared with the draw primitive.
    card_rgba: std::cell::Cell<u32>,
    /// Current hovered gallery index, absent outside a hit.
    gallery_hover: std::cell::Cell<Option<u32>>,
    /// Native workspace press capture retained until release or cancellation.
    input: crate::workspace_input::Capture,
    /// Optional frame meter advanced by widget events.
    fps: Option<crate::workspace_fps::Meter>,
}

#[cfg(test)]
fn surface_for_content_session(content_session: u64) -> Surface {
    Surface {
        high: 1,
        low: 2,
        width: 640,
        height: 480,
        frame: Some(crate::view_model::test_support::physical_frame(
            content_session,
            1,
            1,
            640,
            480,
        )),
        crop: None,
        display_extent: None,
        viewer_identity: None,
        fit_revision: 0,
    }
}

#[cfg(test)]
mod redraw_tests {
    use super::*;
    use iced::widget::shader::Program as _;

    #[test]
    fn redraw_rebind_cancels_pressed_owner_without_projecting_a_point() {
        use crate::generated::{PresentationSourceKind, WorkspaceMouseKind};
        let (connection, _capture) = crate::transport_connection::Connection::test_channel();
        let binding = crate::workspace_input::Binding::default().for_source(
            PresentationSourceKind::Explore,
            1,
            None,
        );
        binding.set_connection(Some(connection.clone()));
        let mut program = Program::<()> {
            live_capture: None,
            show_fps: true,
            input: Some(binding.clone()),
            surface: surface_for_content_session(1),
            publish: None,
            local: None,
            placement: Placement::Contain,
            role: Role::Viewer,
            control_id: "redraw.binding",
        };
        let mut state = WorkspaceViewport::default();
        let bounds = Rectangle::with_size(iced::Size::new(640.0, 480.0));
        let cursor = mouse::Cursor::Available(iced::Point::new(32.0, 48.0));
        program.update(
            &mut state,
            &Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
            bounds,
            cursor,
        );
        connection.flush(|| 4, |_| Ok(())).unwrap();
        program.input = Some(binding.for_source(PresentationSourceKind::Predict, 2, None));
        let redraw = Event::Window(iced::window::Event::RedrawRequested(
            iced::time::Instant::now(),
        ));
        program.update(&mut state, &redraw, bounds, cursor);
        assert!(state.fps.is_some());
        let mut cancel = crate::workspace_input::record(WorkspaceMouseKind::Cancel, None);
        cancel.source = PresentationSourceKind::Explore;
        cancel.documentepoch = 1;
        cancel.peerepoch = 1;
        let expected = crate::generated::encode_workspace_mouse(cancel)
            .unwrap()
            .encode()
            .unwrap();
        let mut output = Vec::new();
        connection.capture_output(&mut output).unwrap();
        assert_eq!(output, vec![expected]);
        program.update(&mut state, &redraw, bounds, cursor);
        connection
            .flush(|| 4, |_| panic!("unchanged redraw emits no input"))
            .unwrap();
    }
}
