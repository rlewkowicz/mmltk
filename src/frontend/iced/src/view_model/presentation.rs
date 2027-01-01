use super::*;
use crate::generated::{LiveCaptureFacts, LiveCaptureMode, LiveFrameGeometry, LiveImageMetadata};
use crate::generated::{PresentationApplicationEvent, PresentationApplicationReply};
use crate::presentation_surface::{self, Surface};

/// Describes gallery recovery independently of the dataset's logical readiness.
#[derive(Debug, Clone, Copy, Default)]
pub(crate) enum GalleryPresentation {
    /// Indicates that no gallery recovery is currently presented.
    #[default]
    Inactive,
    /// Signals work to restore a previously selected gallery.
    Restoring,
    /// Marks a gallery with no usable presentation for the current selection.
    Unavailable,
}

/// Tracks which native presentation the viewer wants and which frames it can use.
#[derive(Debug, Clone, Default)]
pub(super) struct PresentationModel {
    /// Identifies the source kind currently selected for display.
    foreground: Option<PresentationSourceKind>,
    /// Describes restoration of the visible gallery.
    gallery_presentation: GalleryPresentation,
    /// Remembers the registered source already requested from native presentation.
    sent: Option<PresentationSourceIdentity>,
    /// Pairs a Live drawable product with the metadata of its original capture.
    drawable_live: Option<LiveDrawable>,
    /// Retains the selected Explore detail's annotation action beyond retirement of its display
    /// slot.
    explore_annotation: Option<ExploreAnnotation>,
}

/// Ties an annotation open action to a dataset selection and graphics publication.
#[derive(Debug, Clone)]
struct ExploreAnnotation {
    /// Guards against reuse of an image index after a dataset change.
    dataset: u64,
    /// Matches the detail selection within the owning dataset.
    index: u32,
    /// Identifies the publication whose withdrawal invalidates this action.
    owner: VisualFrame,
    /// Preserves the opening parameters recovered from the selected detail.
    request: crate::generated::AnnotationOpen,
}

/// Retains the displayed Live surface, output identity and shared capture input together.
#[derive(Debug, Clone)]
struct LiveDrawable {
    /// Holds the drawable prediction surface used for read admission.
    surface: Surface,
    /// Identifies the output frame which can differ from its capture after processing.
    product: VisualFrame,
    /// Shares the underlying Live image metadata with graphics consumers.
    input: std::sync::Arc<LiveImageMetadata>,
}

/// The physical product and its paired Live input, admitted together with the
/// current drawable. The drawable supplies the source for new upscale work.
pub(crate) struct LiveDraw<'a> {
    /// Identifies the drawn surface from which annotation can be requested.
    pub surface: Surface,
    /// Names the actual product paired with the drawn surface.
    pub product: VisualFrame,
    /// Keeps the drawn product's capture metadata alive.
    input: std::sync::Arc<LiveImageMetadata>,
    /// Borrows the current drawable input for new work on the base image.
    drawable: &'a LiveImageMetadata,
    /// Records whether the input matches the analyzed frame held by Live.
    held: bool,
}

impl<'a> LiveDraw<'a> {
    /// Borrow input metadata only for a product identical to its original frame.
    pub(crate) fn native(&self) -> Option<&LiveImageMetadata> {
        (self.product == self.input.frame).then_some(self.input.as_ref())
    }

    /// Return metadata only for a held native frame.
    pub(crate) fn held(&self) -> Option<&LiveImageMetadata> {
        self.native().filter(|_| self.held)
    }

    /// Borrow the drawable input frame and document facts for new viewer operations.
    pub(crate) fn base_source(
        &self,
    ) -> (&'a VisualFrame, &'a crate::generated::VisualDocumentFacts) {
        (&self.drawable.frame, &self.drawable.document)
    }
}

impl PresentationModel {
    /// Read the current foreground source kind.
    pub(super) fn foreground(&self) -> Option<PresentationSourceKind> {
        self.foreground
    }

    /// Allow a future refresh to submit the same source again.
    pub(super) fn clear_sent(&mut self) {
        self.sent = None;
    }

    /// Change foreground source and invalidate the last send only when the kind changes.
    fn select(&mut self, foreground: Option<PresentationSourceKind>) {
        if self.foreground != foreground {
            self.foreground = foreground;
            self.clear_sent();
        }
    }

    /// Retire a departing selection's action while preserving a newer graphics action that arrived
    /// before its busy reply.
    pub(super) fn reconcile_explore_annotation(
        &mut self,
        state: &crate::generated::ExploreSnapshot,
        previous_selection: Option<(u64, Option<u32>)>,
    ) {
        if self.explore_annotation.as_ref().is_some_and(|action| {
            // A graphics publication can precede the busy reply for its
            // selection. Retire an action belonging to the departing logical
            // selection, while retaining a newer admitted graphics action.
            previous_selection.is_none_or(|(dataset, image)| {
                dataset == action.dataset && image == Some(action.index)
            }) && (state.mode != crate::generated::ExploreMode::Detail
                || (!state.busy && !state.ready)
                || state.dataset.identity != action.dataset
                || state.selectedimage != Some(action.index))
        }) {
            self.explore_annotation = None;
        }
    }

    /// Resolve the registered foreground identity only when a new send is needed.
    fn refresh(&self) -> Option<PresentationSourceIdentity> {
        let source = crate::generated::registered_presentation_source(self.foreground?)?;
        (self.sent.as_ref() != Some(&source)).then_some(source)
    }
}

/// Require detail mode and matching image selection, content and overlays for validation.
pub(super) fn matching_validation_detail(
    state: &crate::generated::ValidationSnapshot,
    image: &crate::generated::ValidationImageMetadata,
) -> bool {
    state.detail
        && image.detail
        && state.selected == image.selected
        && state.contentidentity == image.contentidentity
        && state.overlays == image.overlays
}

impl LiveCaptureFacts {
    /// Compare the Live capture source and its identity with frame geometry.
    pub(crate) fn matches_source(&self, geometry: &LiveFrameGeometry) -> bool {
        self.source == geometry.source && self.identity == geometry.identity
    }
}

/// Require preview geometry with matching capture identity and source extent.
fn matching_live_preview(capture: &LiveCaptureFacts, frame: &LiveFrameGeometry) -> bool {
    frame.preview && capture.matches_source(frame) && frame.sourceextent == capture.sourceextent
}

/// Exclude previews and verify committed crop, regions and geometry while capture runs.
fn matching_live_image(state: &LiveSnapshot, image: &LiveImageMetadata) -> bool {
    if image.capture.preview {
        return false;
    }
    if state.running {
        state.capture.matches_source(&image.capture)
            && image.capture.sourceextent == state.capture.sourceextent
            && image.capture.sampled == state.capture.committed
            && image.capture.cropregions == state.capture.regions
    } else {
        true
    }
}

/// Recognize the exact analyzed held frame under a nonzero held selection.
fn held_live_image(state: &LiveSnapshot, image: &LiveImageMetadata) -> bool {
    state.hold == crate::generated::LiveHoldPhase::Held
        && state.heldselection != 0
        && image.analyzed
        && state.heldframe.as_ref() == Some(&image.frame)
}

impl ApplicationModel {
    /// Return the presentation state used to choose gallery status text.
    pub(crate) fn gallery_presentation(&self) -> GalleryPresentation {
        self.presentation_model.gallery_presentation
    }

    /// Update the gallery recovery state independently of native data.
    pub(crate) fn set_gallery_presentation(&mut self, presentation: GalleryPresentation) {
        self.presentation_model.gallery_presentation = presentation;
    }

    /// Expose the selected presentation kind to the workspace.
    pub(crate) fn foreground_visual(&self) -> Option<PresentationSourceKind> {
        self.presentation_model.foreground()
    }

    /// Capture the annotation action for a selected Explore detail publication.
    pub(crate) fn observe_explore_action(
        &mut self,
        frame: crate::presentation_surface::FrameReady,
    ) {
        let Some((owner, image)) =
            presentation_surface::metadata::selected_explore_publication(frame)
        else {
            return;
        };
        self.presentation_model.explore_annotation = image
            .selectedimage
            .filter(|_| image.mode == crate::generated::ExploreMode::Detail)
            .map(|index| ExploreAnnotation {
                dataset: image.dataset.identity,
                index,
                owner,
                request: presentation_surface::explore_annotation_request(&image),
            });
    }

    /// Release retained Explore annotation and Live drawable associations.
    pub(crate) fn clear_graphics_selection(&mut self) {
        self.presentation_model.explore_annotation = None;
        self.presentation_model.drawable_live = None;
    }

    /// Discard an action when its owning publication or input frame is withdrawn.
    pub(crate) fn withdraw_explore_action(
        &mut self,
        withdrawal: crate::presentation_surface::Withdrawal,
    ) {
        if self
            .presentation_model
            .explore_annotation
            .as_ref()
            .is_some_and(|action| {
                withdrawal.covers(&action.owner) || withdrawal.covers(&action.request.source)
            })
        {
            self.presentation_model.explore_annotation = None;
        }
    }

    /// Apply the current annotation learning profile even to an older retained image.
    pub(crate) fn profiled_annotation(
        &self,
        mut request: crate::generated::AnnotationOpen,
    ) -> crate::generated::AnnotationOpen {
        if let Some(settings) = self.settings_snapshot.as_ref() {
            request.learningprofile = settings
                .settingsstate
                .workflows
                .annotate
                .learningprofile
                .clone();
        }
        request
    }

    /// Return a profiled action only for the selected dataset detail with no superseding selection.
    pub(crate) fn selected_detail_source(&self) -> Option<crate::generated::AnnotationOpen> {
        let snapshot = self.explore.snapshot.as_ref()?;
        let selected = snapshot.selectedimage?;
        if snapshot.mode != crate::generated::ExploreMode::Detail
            || self
                .explore
                .requested_selection
                .is_some_and(|image| image != selected)
        {
            return None;
        }
        self.presentation_model
            .explore_annotation
            .as_ref()
            .filter(|action| {
                action.dataset == snapshot.dataset.identity && action.index == selected
            })
            .map(|action| self.profiled_annotation(action.request.clone()))
    }

    /// Bind the drawable to its Live capture metadata or clear it if the pairing is invalid.
    pub(crate) fn set_drawable_live(&mut self, surface: Option<Surface>) {
        self.presentation_model.drawable_live = surface
            .and_then(presentation_surface::drawable_prediction)
            .and_then(|(surface, objects)| {
                let input = objects.live_metadata()?;
                (objects.input_frame().source.kind == PresentationSourceKind::Live).then(|| {
                    LiveDrawable {
                        surface,
                        product: objects.frame().clone(),
                        input: input.clone(),
                    }
                })
            });
    }

    /// Check the retained drawable against the currently drawn crop preview.
    pub(crate) fn live_preview_matches(&self) -> bool {
        self.presentation_model
            .drawable_live
            .as_ref()
            .is_some_and(|image| self.live_preview_for(image.surface, &image.input))
    }

    /// Require a drawn matching preview while Live is running in edit mode.
    pub(crate) fn live_preview_for(&self, surface: Surface, candidate: &LiveImageMetadata) -> bool {
        let Some(snapshot) = self.live_snapshot.as_ref() else {
            return false;
        };
        snapshot.running
            && snapshot.capture.mode == LiveCaptureMode::Editing
            && matching_live_preview(&snapshot.capture, &candidate.capture)
            && presentation_surface::matches_drawn_preview(surface, candidate)
    }

    /// Keep the picker visible across startup, editing and pending crop or preview transitions.
    pub(crate) fn live_picker_workspace(&self) -> bool {
        if self.has_pending(ApplicationIntentEndpoint::LiveStart) {
            return true;
        }
        self.live_snapshot.as_ref().is_some_and(|state| {
            state.running
                && (state.capture.mode != LiveCaptureMode::Processing
                    || self.has_pending(ApplicationIntentEndpoint::LiveBeginCropEdit)
                    || state.croppending
                    || self
                        .presentation_model
                        .drawable_live
                        .as_ref()
                        .is_some_and(|image| {
                            matching_live_preview(&state.capture, &image.input.capture)
                        }))
        })
    }

    /// Request repaint of a running, uncancelled held frame for pending assistance or a newer
    /// successful view revision.
    pub(crate) fn live_processing_repaint(&self, paired: Option<&LiveImageMetadata>) -> bool {
        let Some(state) = self.live_snapshot.as_ref().filter(|state| state.running) else {
            return false;
        };
        if state.hold != crate::generated::LiveHoldPhase::Held {
            // Native frame offers and completion events already schedule the
            // next draw while following capture.
            return false;
        }
        // A native edit can start before there is a replacement graphics offer.
        // Only the incumbent for this held selection owns that interim repaint.
        !state.cancellationrequested
            && paired.is_some_and(|image| {
                matching_live_image(state, image)
                    && held_live_image(state, image)
                    && (state.assistpending
                        || (state.viewfailure.is_empty()
                            && state.view.revision > image.view.revision))
            })
    }

    /// Borrow capture state only when no start or crop transition blocks receiver input.
    fn live_receiver_snapshot(&self) -> Option<&LiveSnapshot> {
        self.live_snapshot.as_ref().filter(|state| {
            !state.croppending
                && !self.any_pending(ApplicationIntentEndpoint::is_live_start_or_crop)
                && (!state.running || state.capture.mode == LiveCaptureMode::Processing)
        })
    }

    /// The renderer admits this geometry with its exact drawn publication.
    /// Newer frames and physical slot reuse do not invalidate rectangle input;
    /// capture changes and selection of a derived product still do.
    pub(crate) fn drawn_live_image(&self) -> Option<(Surface, std::sync::Arc<LiveImageMetadata>)> {
        let state = self.live_receiver_snapshot();
        let drawn = presentation_surface::drawn_live_geometry();
        let drawable = self.presentation_model.drawable_live.as_ref();
        #[cfg(target_arch = "wasm32")]
        if presentation_surface::surface_trace_enabled() {
            presentation_surface::emit_surface_trace(&format!(
                "{{\"event\":\"iced.live.mapping_owners\",\"state\":{},\"drawn\":{},\"drawable\":{}}}",
                state.is_some(),
                drawn.is_some(),
                drawable.is_some()
            ));
        }
        let state = state?;
        let (surface, input) = drawn?;
        let drawable = drawable?;
        let native = drawable.product == drawable.input.frame;
        let capture =
            matching_live_image(state, &input) && matching_live_image(state, &drawable.input);
        #[cfg(target_arch = "wasm32")]
        if presentation_surface::surface_trace_enabled() {
            presentation_surface::emit_surface_trace(&format!(
                "{{\"event\":\"iced.live.mapping_admission\",\"native\":{},\"capture\":{},\"drawn_revision\":{},\"drawable_revision\":{}}}",
                native, capture, input.frame.revision, drawable.input.frame.revision
            ));
        }
        (native && capture).then_some((surface, input))
    }

    /// Pair a drawn native Live frame with its spatial binding for region interaction.
    pub(crate) fn live_region_mapping(
        &self,
    ) -> Option<(crate::generated::LiveSpatialBinding, VisualFrame)> {
        let (_, image) = self.drawn_live_image()?;
        Some((image.capture.spatial_binding(), image.frame.clone()))
    }

    /// Require a drawn product and readable Live drawable before checking capture admission.
    pub(crate) fn live_draw(&self) -> Option<LiveDraw<'_>> {
        let (surface, product, input) = presentation_surface::drawn_live()?;
        let drawable = self.presentation_model.drawable_live.as_ref()?;
        if !presentation_surface::has_live_read(drawable.surface.frame?) {
            return None;
        }
        self.admit_live_draw(surface, product, input)
    }

    /// Controls describe the retained image, independently of per-frame GPU read
    /// turnover. Pixel-consuming actions still use live_draw at dispatch time.
    pub(crate) fn live_controls(&self) -> Option<LiveDraw<'_>> {
        let drawable = self.presentation_model.drawable_live.as_ref()?;
        self.admit_live_draw(
            drawable.surface,
            drawable.product.clone(),
            drawable.input.clone(),
        )
    }

    /// Accept drawn and drawable inputs only when both match the receiver and record held status.
    fn admit_live_draw(
        &self,
        surface: Surface,
        product: VisualFrame,
        input: std::sync::Arc<LiveImageMetadata>,
    ) -> Option<LiveDraw<'_>> {
        let state = self.live_receiver_snapshot()?;
        let image = &self.presentation_model.drawable_live.as_ref()?.input;
        if !matching_live_image(state, image) || !matching_live_image(state, &input) {
            return None;
        }
        let held = held_live_image(state, &input);
        Some(LiveDraw {
            surface,
            product,
            input,
            drawable: image,
            held,
        })
    }

    /// Build a profiled annotation request from the admitted Live draw or current viewer.
    pub(crate) fn viewer_annotation_request(
        &self,
        page: FeatureId,
    ) -> Option<crate::generated::AnnotationOpen> {
        let request = if page == FeatureId::Live {
            let draw = self.live_draw()?;
            draw.surface.annotation_request(&draw.product)
        } else {
            presentation_surface::viewer_annotation_request()?
        };
        Some(self.profiled_annotation(request))
    }

    /// Match Explore detail metadata to dataset, selection, overlay pixels and pending navigation.
    fn matching_explore_detail(&self, image: &crate::generated::ExploreImageMetadata) -> bool {
        self.explore.snapshot.as_ref().is_some_and(|state| {
            state.mode == crate::generated::ExploreMode::Detail
                && image.mode == state.mode
                && image.dataset.identity == state.dataset.identity
                && image.selectedimage == state.selectedimage
                && image.overlay.same_pixels(&state.overlay)
                && self
                    .explore
                    .requested_selection
                    .is_none_or(|id| Some(id) == image.selectedimage)
        })
    }

    /// Resolve the current underlying frame and document for the viewer's upscale selection.
    pub(crate) fn viewer_base_source(
        &self,
    ) -> Option<(VisualFrame, crate::generated::VisualDocumentFacts)> {
        self.viewer_base_for(self.requested_upscale.as_ref())
    }

    /// Find a usable native source and document compatible with the requested viewer context.
    fn viewer_base_for(
        &self,
        selected: Option<&crate::generated::UpscaleRequest>,
    ) -> Option<(VisualFrame, crate::generated::VisualDocumentFacts)> {
        let kind = match self.foreground_visual()? {
            PresentationSourceKind::Upscale => selected?.source.source.kind,
            foreground => foreground,
        };
        if kind == PresentationSourceKind::Live {
            let draw = self.live_draw()?;
            let (frame, document) = draw.base_source();
            return Some((frame.clone(), document.clone()));
        }
        let (frame, document) = presentation_surface::drawn_viewer_source()?;
        if frame.source.kind != kind {
            return None;
        }
        let (surface, _) = presentation_surface::drawn_detail()?;
        match kind {
            PresentationSourceKind::Explore => {
                let image = presentation_surface::metadata::paired::<
                    crate::generated::ExploreImageMetadata,
                >(surface.frame?)?;
                if !self.matching_explore_detail(&image) {
                    return None;
                }
            }
            PresentationSourceKind::Validation => {
                let state = self.workflow.validation.as_ref()?;
                let image = presentation_surface::metadata::paired::<
                    crate::generated::ValidationImageMetadata,
                >(surface.frame?)?;
                if !matching_validation_detail(state, &image) {
                    return None;
                }
            }
            PresentationSourceKind::Predict => {}
            _ => return None,
        }
        Some((frame, document))
    }
    /// Prefer the requested upscale's original source kind and otherwise use Explore.
    pub(crate) fn viewer_native_kind(&self) -> PresentationSourceKind {
        self.requested_upscale
            .as_ref()
            .map_or(PresentationSourceKind::Explore, |request| {
                request.source.source.kind
            })
    }
    /// Construct an upscale request from an available viewer base and chosen kernel.
    pub(crate) fn viewer_upscale_request(
        &self,
        kernel: crate::generated::UpscaleKernel,
    ) -> Option<crate::generated::UpscaleRequest> {
        let (source, document) = self.viewer_base_source()?;
        self.upscale_available_for(Some(&source))
            .then(|| crate::generated::UpscaleRequest {
                source: source.clone(),
                document: document.clone(),
                kernel,
            })
    }

    /// Capture the admitted base and select a completed upscale immediately when available.
    pub(crate) fn select_viewer_upscale(
        &mut self,
        kernel: crate::generated::UpscaleKernel,
    ) -> bool {
        let Some(request) = self.viewer_upscale_request(kernel) else {
            return false;
        };
        // This request was captured from the admitted receiver in this action.
        let completed = self.completed_upscale(&request).is_some();
        self.install_upscale_request(request, completed);
        true
    }

    /// Install an explicit upscale choice after checking for a current result.
    pub fn request_upscale(&mut self, request: crate::generated::UpscaleRequest) {
        let completed = self.current_upscale_for(&request).is_some();
        self.install_upscale_request(request, completed);
    }

    /// Remember the request and choose the completed product or its native source as foreground.
    fn install_upscale_request(
        &mut self,
        request: crate::generated::UpscaleRequest,
        completed: bool,
    ) {
        let foreground = if completed {
            PresentationSourceKind::Upscale
        } else {
            request.source.source.kind
        };
        self.requested_upscale = Some(request);
        self.set_foreground_visual(Some(foreground));
    }

    /// Identify the upscale kernel actually drawn for the current viewer base.
    pub fn displayed_upscale_kernel(&self) -> Option<crate::generated::UpscaleKernel> {
        let (source, document) = self.viewer_base_source()?;
        let (surface, _) = presentation_surface::drawn_detail()?;
        self.upscale_kernel_for_draw(&source, &document, surface)
    }

    /// Require matching frame content, input and drawn document before reporting a kernel.
    pub(crate) fn upscale_kernel_for_draw(
        &self,
        source: &VisualFrame,
        document: &crate::generated::VisualDocumentFacts,
        surface: Surface,
    ) -> Option<crate::generated::UpscaleKernel> {
        let frame = surface.frame?;
        let image = presentation_surface::metadata::paired::<crate::generated::UpscaleImageMetadata>(
            frame,
        )?;
        let (_, drawn_document) = presentation_surface::drawn_viewer_source()?;
        (frame.matches_content(&image.frame)
            && &image.input == source
            && &drawn_document == document)
            .then_some(image.kernel)
    }

    /// Check that the busy upscale operation belongs to this viewer request.
    pub(crate) fn viewer_upscale_busy(&self) -> bool {
        self.requested_upscale.as_ref().is_some_and(|request| {
            self.upscale_snapshot
                .as_ref()
                .is_some_and(|state| state.busy && state.pending.as_ref() == Some(request))
        })
    }

    /// Find a completed upscale still valid for the viewer's requested source.
    pub fn current_upscale(&self) -> Option<&crate::generated::UpscaleSnapshot> {
        self.current_upscale_for(self.requested_upscale.as_ref()?)
    }

    /// Check source-specific selection and geometry before returning a completed upscale.
    fn current_upscale_for(
        &self,
        request: &crate::generated::UpscaleRequest,
    ) -> Option<&crate::generated::UpscaleSnapshot> {
        let kind = request.source.source.kind;
        if Self::valid_visual_source(&request.source).is_none() {
            return None;
        }
        // Matching a completed request is a lifecycle inquiry. Its source can
        // already have relinquished its read while the derived view is retained.
        let matched = match kind {
            PresentationSourceKind::Explore => {
                let offered = presentation_surface::metadata::offered_for::<
                    crate::generated::ExploreImageMetadata,
                >(&request.source)?;
                self.matching_explore_detail(&offered) && offered.document == request.document
            }
            PresentationSourceKind::Validation => {
                let state = self.workflow.validation.as_ref()?;
                let offered = presentation_surface::metadata::offered_for::<
                    crate::generated::ValidationImageMetadata,
                >(&request.source)?;
                matching_validation_detail(state, &offered) && offered.document == request.document
            }
            PresentationSourceKind::Predict => presentation_surface::metadata::offered_for::<
                crate::generated::PredictImageMetadata,
            >(&request.source)
            .is_some_and(|offered| offered.document == request.document),
            PresentationSourceKind::Live => {
                let state = self.live_receiver_snapshot()?;
                presentation_surface::metadata::offered_for::<LiveImageMetadata>(&request.source)
                    .map_or_else(
                        || {
                            !state.running
                                && self.requested_upscale.as_ref() == Some(request)
                                && presentation_surface::metadata::offered::<LiveImageMetadata>()
                                    .is_none()
                        },
                        |offered| {
                            !offered.capture.preview
                                && matching_live_image(state, &offered)
                                && offered.document == request.document
                        },
                    )
            }
            _ => false,
        };
        if !matched {
            return None;
        }
        self.completed_upscale(request)
    }

    /// Require a ready matching kernel and an available method with this exact completed request.
    fn completed_upscale(
        &self,
        request: &crate::generated::UpscaleRequest,
    ) -> Option<&crate::generated::UpscaleSnapshot> {
        let upscale = self.upscale_snapshot.as_ref()?;
        (upscale.ready
            && upscale.kernel == request.kernel
            && upscale
                .methods
                .iter()
                .any(|method| method.available && method.completed.as_ref() == Some(request)))
        .then_some(upscale)
    }

    /// Return the drawn Explore detail frame only while its selection remains current.
    pub fn viewed_explore_frame(&self) -> Option<VisualFrame> {
        let explore = self.explore.snapshot.as_ref()?;
        if explore.mode != crate::generated::ExploreMode::Detail
            || explore.selectedimage.is_none()
            || self
                .explore
                .requested_selection
                .is_some_and(|image| explore.selectedimage != Some(image))
        {
            return None;
        }
        let (surface, _) = presentation_surface::drawn_detail()?;
        let offered = presentation_surface::metadata::paired::<
            crate::generated::ExploreImageMetadata,
        >(surface.frame?)?;
        if offered.selectedimage != explore.selectedimage
            || offered.dataset.identity != explore.dataset.identity
        {
            return None;
        }
        let product = presentation_surface::metadata::product(surface.frame?)?;
        (Some(product.source.kind) == self.foreground_visual()).then_some(product)
    }
    /// Reject an absent source, zero instance, empty extent or unversioned frame.
    pub fn valid_visual_source(frame: &VisualFrame) -> Option<PresentationSourceIdentity> {
        (frame.source.kind != PresentationSourceKind::None
            && frame.source.instance != 0
            && frame.extent.width != 0
            && frame.extent.height != 0
            && frame.revision != 0)
            .then(|| frame.source.clone())
    }

    /// Map pages with visual output to their native presentation kind.
    pub(crate) fn page_visual_source(page: FeatureId) -> Option<PresentationSourceKind> {
        match page {
            FeatureId::Validate => Some(PresentationSourceKind::Validation),
            FeatureId::Predict => Some(PresentationSourceKind::Predict),
            FeatureId::Live => Some(PresentationSourceKind::Live),
            FeatureId::Explore => Some(PresentationSourceKind::Explore),
            FeatureId::Annotate => Some(PresentationSourceKind::Annotation),
            FeatureId::Train | FeatureId::Export => None,
        }
    }

    /// Select the desired source kind for subsequent presentation refresh.
    pub(crate) fn set_foreground_visual(&mut self, foreground: Option<PresentationSourceKind>) {
        self.presentation_model.select(foreground);
    }

    /// Resolve the foreground for a workflow while accounting for the active viewer.
    pub fn set_foreground_feature(&mut self, feature: FeatureId) {
        let destination = Self::page_visual_source(feature);
        let foreground = self.foreground_visual();
        let viewer_page = matches!(
            feature,
            FeatureId::Explore | FeatureId::Validate | FeatureId::Predict | FeatureId::Live
        );
        let request_belongs = self
            .requested_upscale
            .as_ref()
            .is_none_or(|request| Some(request.source.source.kind) == destination);
        let same_owner = (foreground == destination && request_belongs)
            || (foreground == Some(PresentationSourceKind::Upscale)
                && self
                    .requested_upscale
                    .as_ref()
                    .is_some_and(|request| Some(request.source.source.kind) == destination));
        if viewer_page && same_owner {
            return;
        }
        self.abandon_viewer();
        self.set_foreground_visual(Self::page_visual_source(feature));
    }

    /// Clear requested and sent upscale work and pending Explore selection targets.
    pub(crate) fn abandon_viewer(&mut self) {
        self.requested_upscale = None;
        self.sent_upscale = None;
        self.explore.requested_selection = None;
        self.explore.desired_selection = None;
    }

    /// Forget the last submission so presentation can be requested again.
    pub(crate) fn invalidate_presentation_selection(&mut self) {
        self.presentation_model.clear_sent();
    }

    /// Return an unsent foreground identity only while connected without a pending selection.
    pub fn presentation_refresh(&self) -> Option<PresentationSourceIdentity> {
        if self.connection != ConnectionState::Connected
            || self.has_pending(ApplicationIntentEndpoint::PresentationSelect)
        {
            return None;
        }
        self.presentation_model.refresh()
    }

    /// Reconstruct the foreground identity for recovery regardless of the last submission.
    pub fn presentation_recovery_refresh(&self) -> Option<PresentationSourceIdentity> {
        crate::generated::registered_presentation_source(self.foreground_visual()?)
    }

    /// Remember a submitted identity only if its kind still owns the foreground.
    pub fn record_presentation_sent(&mut self, source: PresentationSourceIdentity) {
        if self.foreground_visual() == Some(source.kind) {
            self.presentation_model.sent = Some(source);
        }
    }
}

impl crate::generated::PresentationApplicationProjection<UiError> for ApplicationModel {
    /// Merge full presentation state without failure details.
    fn project_presentation_snapshot(&mut self, value: PresentationState) -> Result<(), UiError> {
        self.install_presentation_snapshot(value, None).map(|_| ())
    }

    /// Deliver a failed presentation snapshot with the accompanying native diagnostic.
    fn project_presentation_event(
        &mut self,
        event: PresentationApplicationEvent,
    ) -> Result<(), UiError> {
        match event {
            PresentationApplicationEvent::PresentationFailed(value) => {
                self.install_presentation_snapshot(value.snapshot, Some(value.detail))?;
            }
        }
        Ok(())
    }

    /// Merge a presentation reply through the common snapshot path.
    fn project_presentation_reply(
        &mut self,
        _correlation: u64,
        reply: PresentationApplicationReply,
    ) -> Result<(), UiError> {
        let snapshot = reply.into_snapshot();
        self.install_presentation_snapshot(snapshot, None)?;
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view_model::test_support::*;

    #[test]
    fn live_product_waits_for_the_drawn_crop_in_either_arrival_order() {
        use crate::generated::LiveCaptureMode;
        use crate::presentation_surface as surface;
        for (graphics_first, source) in [true, false].into_iter().flat_map(|order| {
            crate::generated::LIVE_SOURCE_VALUES
                .iter()
                .copied()
                .map(move |source| (order, source))
        }) {
            surface::reset_test_releases();
            let mut model = bootstrapped();
            model.set_foreground_feature(FeatureId::Live);
            let mut state = screen_editing();
            state.capture.source = source;
            let preview = live_image(&state, 10, true);
            model.live_snapshot = Some(state.clone());
            let first = live_surface(&preview, 1);
            assert!(surface::accept_publication(first.frame.unwrap()));
            let read = surface::test_sample_read(first.frame.unwrap());
            model.set_drawable_live(Some(first));
            presentation_surface::record_workspace_draw(first, surface::Placement::Contain);
            assert!(!model.live_preview_matches());
            presentation_surface::record_workspace_draw(first, surface::Placement::Fitted);
            assert!(model.live_preview_matches());
            assert!(surface::viewer_annotation_request().is_none());
            assert!(model.viewer_base_source().is_none());

            let old = live_image(&state, 11, false);
            state.capture.committed.x += 27;
            state.capture.mode = LiveCaptureMode::Processing;
            let crop = live_image(&state, 12, false);
            let mut old_read = None;
            if !graphics_first {
                model.live_snapshot = Some(state.clone());
                assert!(model.live_picker_workspace());
                assert!(model.viewer_base_source().is_none());
                // Same dimensions and capture identity, different sampled origin.
                let previous = live_surface(&old, 2);
                assert!(surface::accept_publication(previous.frame.unwrap()));
                old_read = Some(surface::test_sample_read(previous.frame.unwrap()));
                presentation_surface::record_workspace_draw(previous, surface::Placement::Contain);
            }
            drop(read);
            let current = live_surface(&crop, 3);
            assert!(surface::accept_publication(current.frame.unwrap()));
            let current_read = surface::test_sample_read(current.frame.unwrap());
            model.set_drawable_live(Some(current));
            assert!(model.viewer_base_source().is_none());
            presentation_surface::record_workspace_draw(current, surface::Placement::Contain);
            drop(old_read);
            if graphics_first {
                assert!(model.live_picker_workspace());
                assert!(model.viewer_base_source().is_none());
            }
            model.live_snapshot = Some(state.clone());
            assert!(!model.live_picker_workspace());
            assert_eq!(model.viewer_base_source().unwrap().0, crop.frame);
            state.capture.identity.session += 1;
            model.live_snapshot = Some(state.clone());
            assert!(model.viewer_base_source().is_none());

            // Stop restores an independently retained exact product from an older session.
            state.running = false;
            model.live_snapshot = Some(state);
            assert_eq!(model.viewer_base_source().unwrap().0, crop.frame);
            assert_eq!(
                model
                    .viewer_annotation_request(FeatureId::Live)
                    .unwrap()
                    .source,
                crop.frame
            );
            // The derived product has its own physical read and retains the original
            // capture metadata. Ordinary Annotation opens that displayed product.
            let derived_surface = live_upscale_surface(&model, &crop, 4);
            let enlarged = surface::metadata::product(derived_surface.frame.unwrap()).unwrap();
            assert_eq!(enlarged.source.kind, PresentationSourceKind::Upscale);
            assert_eq!(
                enlarged.extent,
                crop.frame
                    .extent
                    .checked_scale(crate::generated::UpscaleImageMetadata::OUTPUT_SCALE)
                    .unwrap()
            );
            assert!(surface::accept_publication(derived_surface.frame.unwrap()));
            let derived_read = surface::test_sample_read(derived_surface.frame.unwrap());
            surface::record_workspace_draw(derived_surface, surface::Placement::Contain);
            let draw = model.live_draw().unwrap();
            assert_eq!(draw.base_source().0, &crop.frame);
            assert!(draw.native().is_none() && draw.held().is_none());
            assert_eq!(
                model
                    .viewer_annotation_request(FeatureId::Live)
                    .unwrap()
                    .source,
                enlarged
            );
            drop(current_read);
            assert!(model.live_draw().is_none());
            assert!(model.live_controls().is_some());
            model.set_drawable_live(Some(derived_surface));
            assert_eq!(model.viewer_base_source().unwrap().0, crop.frame);
            drop(derived_read);
            assert!(model.viewer_base_source().is_none());
            assert!(model.viewer_annotation_request(FeatureId::Live).is_none());
            let controls = model.live_controls().unwrap();
            assert_eq!(controls.product, enlarged);
            assert_eq!(controls.base_source().0, &crop.frame);
            model.set_drawable_live(None);
            assert!(model.live_controls().is_none());
        }
        surface::reset_test_releases();
    }

    fn select_upscale_source(
        model: &mut ApplicationModel,
        kernel: crate::generated::UpscaleKernel,
    ) -> VisualFrame {
        model.set_foreground_feature(FeatureId::Explore);
        let source = visual_frame(PresentationSourceKind::Explore, 7);
        let explore = model.explore.snapshot.as_mut().unwrap();
        explore.ready = true;
        explore.mode = crate::generated::ExploreMode::Detail;
        explore.selectedimage = Some(3);
        explore.dataset.identity = 13;
        presentation_surface::reset_test_releases();
        let image = crate::generated::ExploreImageMetadata::fixture(explore, source.clone());
        draw_surface(offer_explore(&image, 7));
        model.requested_upscale = Some(crate::generated::UpscaleRequest {
            source: source.clone(),
            kernel,
            document: image.document.clone(),
        });
        source
    }

    #[test]
    fn foreground_selection_is_owned_by_the_destination_page() {
        for origin in crate::generated::FEATURE_ID_VALUES.iter().copied() {
            for results in [false, true] {
                let mut model = bootstrapped();
                model.set_foreground_feature(origin);
                if results {
                    model.workflow.validation.as_mut().unwrap().sampleavailable[0] = true;
                }
                model.abandon_viewer();
                model.set_foreground_feature(FeatureId::Explore);
                assert_eq!(
                    model.foreground_visual(),
                    Some(PresentationSourceKind::Explore)
                );
                assert!(model.requested_upscale.is_none());
            }
        }
    }

    #[test]
    fn an_upscale_source_without_a_viewer_cannot_claim_destination_ownership() {
        for page in [
            FeatureId::Explore,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Live,
        ] {
            let mut model = bootstrapped();
            model.set_foreground_visual(Some(PresentationSourceKind::Upscale));
            model.set_foreground_feature(page);
            assert_eq!(
                model.foreground_visual(),
                ApplicationModel::page_visual_source(page)
            );
        }
    }

    #[test]
    fn same_page_preserves_only_its_own_upscale_request() {
        for page in [
            FeatureId::Explore,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Live,
        ] {
            let native = ApplicationModel::page_visual_source(page).unwrap();
            for source in [
                PresentationSourceKind::Explore,
                PresentationSourceKind::Validation,
                PresentationSourceKind::Predict,
                PresentationSourceKind::Live,
            ] {
                for foreground in [native, source, PresentationSourceKind::Upscale] {
                    let mut model = bootstrapped();
                    let request = crate::generated::UpscaleRequest {
                        source: visual_frame(source, 7),
                        kernel: crate::generated::UpscaleKernel::ShiftLut,
                        document: crate::generated::default_request_upscaleStartdocument().unwrap(),
                    };
                    model.requested_upscale = Some(request.clone());
                    model.set_foreground_visual(Some(foreground));
                    model.set_foreground_feature(page);
                    if source == native {
                        assert_eq!(model.foreground_visual(), Some(foreground));
                        assert_eq!(model.requested_upscale, Some(request));
                    } else {
                        assert_eq!(model.foreground_visual(), Some(native));
                        assert!(model.requested_upscale.is_none());
                    }
                }
            }
        }
    }

    #[test]
    fn validation_upscale_requests_keep_their_source_independent_of_explore() {
        for navigate in [false, true] {
            let mut model = bootstrapped();
            let document = crate::generated::default_request_upscaleStartdocument().unwrap();
            let mut image = select_validation_detail(model.workflow.validation.as_mut().unwrap());
            let source = image.frame.clone();
            let offer = |image: &crate::generated::ValidationImageMetadata, transfer| {
                product_surface(
                    &image.frame,
                    presentation_surface::metadata::encode_product(
                        crate::generated::ApplicationSystem::Validation,
                        image.clone(),
                    ),
                    None,
                    transfer,
                )
            };
            presentation_surface::reset_test_releases();
            draw_surface(offer(&image, 11));
            model.set_foreground_feature(FeatureId::Validate);
            let request = crate::generated::UpscaleRequest {
                source: source.clone(),
                document,
                kernel: crate::generated::UpscaleKernel::Default,
            };
            model.request_upscale(request.clone());
            assert_eq!(
                model.foreground_visual(),
                Some(PresentationSourceKind::Validation)
            );
            let upscale = model.upscale_snapshot.as_mut().unwrap();
            upscale.ready = true;
            upscale.methods[0].available = true;
            upscale.methods[0].completed = Some(request.clone());
            model.request_upscale(request);
            assert_eq!(
                model.foreground_visual(),
                Some(PresentationSourceKind::Upscale)
            );
            assert!(model.current_upscale().is_some());
            model.explore.snapshot.as_mut().unwrap().revision += 1;
            assert!(model.current_upscale().is_some());
            let request = model.requested_upscale.clone().unwrap();
            let mut changed = model.workflow.validation.clone().unwrap();
            changed.sampleselectionrevision += 1;
            if navigate {
                changed.selected = Some(image.samples[1].identity.clone());
            } else {
                changed.overlayselection.revision += 1;
                changed.overlays.predictionboxes = !changed.overlays.predictionboxes;
                changed.overlayselection.value = changed.overlays.clone();
            }
            model.reduce_event(ApplicationEvent::ValidationValidationChanged(
                crate::generated::ValidationChanged {
                    snapshot: changed.clone(),
                },
            ));
            assert_eq!(model.requested_upscale.as_ref(), Some(&request));
            assert_eq!(
                model.foreground_visual(),
                Some(PresentationSourceKind::Validation)
            );
            assert!(model.current_upscale().is_none());
            assert!(model.viewer_base_source().is_none());
            let mut late = model.upscale_snapshot.clone().unwrap();
            late.revision += 1;
            model.reduce_event(ApplicationEvent::UpscaleUpscaleChanged(
                crate::generated::UpscaleChanged { snapshot: late },
            ));
            assert_eq!(
                model.foreground_visual(),
                Some(PresentationSourceKind::Validation)
            );
            if navigate {
                image.selected = changed.selected;
                image.samples[1].crop = image.samples[1].content.clone();
            }
            image.overlays = changed.overlays;
            image.frame.revision += 1;
            draw_surface(offer(&image, 12));
            assert!(model.current_upscale().is_none());
            assert_eq!(model.viewer_base_source().unwrap().0, image.frame);
        }
    }

    fn draw_completed_explore_upscale(
        model: &mut ApplicationModel,
    ) -> crate::generated::UpscaleRequest {
        let kernel = crate::generated::UpscaleKernel::ShiftLut;
        select_upscale_source(model, kernel);
        let request = model.requested_upscale.clone().unwrap();
        let upscale = model.upscale_snapshot.as_mut().unwrap();
        upscale.ready = true;
        upscale.kernel = kernel;
        upscale.methods[1].available = true;
        upscale.methods[1].completed = Some(request.clone());
        let derived = upscale_image(&request, 13);
        crate::presentation_surface::clear_drawn_detail();
        model.sent_upscale = Some(request.clone());
        model.request_upscale(request.clone());
        assert_eq!(
            model.presentation_model.foreground(),
            Some(PresentationSourceKind::Upscale)
        );
        assert_eq!(model.sent_upscale, Some(request.clone()));
        assert_eq!(model.displayed_upscale_kernel(), None);
        let drawn = product_surface(
            &derived.frame,
            presentation_surface::metadata::encode_product(
                crate::generated::ApplicationSystem::Upscale,
                derived.clone(),
            ),
            Some(presentation_surface::metadata::encode_product(
                crate::generated::ApplicationSystem::Explore,
                offered_explore(),
            )),
            31,
        );
        draw_surface(drawn);
        assert_eq!(model.displayed_upscale_kernel(), Some(kernel));
        request
    }

    #[test]
    fn completed_method_requires_matching_draw_and_same_method_click_reselects_it() {
        let mut model = bootstrapped();
        let request = draw_completed_explore_upscale(&mut model);
        let kernel = request.kernel;
        let mut other = request.clone();
        other.kernel = crate::generated::UpscaleKernel::Default;
        model.request_upscale(other);
        assert_eq!(model.displayed_upscale_kernel(), Some(kernel));
        model.request_upscale(request);
        assert_eq!(model.displayed_upscale_kernel(), Some(kernel));
        model.upscale_snapshot.as_mut().unwrap().busy = true;
        assert_eq!(model.displayed_upscale_kernel(), Some(kernel));
        crate::presentation_surface::clear_drawn_detail();
    }

    #[test]
    fn upscale_source_matching_includes_crop_and_legacy_clean_revision() {
        let mut model = bootstrapped();
        let source = select_upscale_source(&mut model, crate::generated::UpscaleKernel::Default);
        let mut other = source.clone();
        other.content.x += 1;
        assert_ne!(
            crate::generated::visual_clean_content_identity(&source),
            crate::generated::visual_clean_content_identity(&other)
        );
        let mut legacy = source.clone();
        legacy.cleanrevision = 0;
        other = legacy.clone();
        other.revision += 1;
        assert_ne!(
            crate::generated::visual_clean_content_identity(&legacy),
            crate::generated::visual_clean_content_identity(&other)
        );
        other = source.clone();
        other.cleanrevision = 42;
        let mut semantic = other.clone();
        semantic.revision += 1;
        assert_eq!(
            crate::generated::visual_clean_content_identity(&other),
            crate::generated::visual_clean_content_identity(&semantic)
        );
    }

    #[test]
    fn annotation_opens_the_selected_explore_reference_after_its_graphics_read_retires() {
        for change in 0..3 {
            presentation_surface::reset_test_releases();
            let (mut model, frame) = explore_presentation();
            let image = offered_explore();
            model.observe_explore_action(frame);
            let old = image;
            let mut image = old.clone();
            image.frame.revision += 1;
            image.frame.cleanrevision = image.frame.revision;
            image.detail.showoriginaldimensions = true;
            let current = offer_explore(&image, 6).frame.unwrap();
            model.observe_explore_action(current);
            presentation_surface::metadata::retire(current);
            presentation_surface::metadata::retire(frame);
            let request = crate::generated::UpscaleRequest {
                source: old.frame.clone(),
                document: old.document.clone(),
                kernel: crate::generated::UpscaleKernel::Default,
            };
            let old_derived = upscale_image(&request, 15);
            let delayed = product_surface(
                &old_derived.frame,
                presentation_surface::metadata::encode_product(
                    crate::generated::ApplicationSystem::Upscale,
                    old_derived.clone(),
                ),
                Some(presentation_surface::metadata::encode_product(
                    crate::generated::ApplicationSystem::Explore,
                    old,
                )),
                7,
            )
            .frame
            .unwrap();
            model.observe_explore_action(delayed);
            presentation_surface::metadata::retire(delayed);
            model.set_foreground_feature(FeatureId::Annotate);
            presentation_surface::clear_drawn_detail();
            let request = model.selected_detail_source().unwrap();
            assert_eq!(request.source, image.frame);
            assert_eq!(
                request,
                presentation_surface::explore_annotation_request(&image)
            );
            assert!(presentation_surface::metadata::surface(frame).is_none());

            let original = model.explore.snapshot.clone().unwrap();
            let mut changed = original.clone();
            changed.revision += 1;
            match change {
                0 => changed.dataset.identity += 1,
                1 => changed.selectedimage = Some(image.selectedimage.unwrap() + 1),
                _ => {
                    changed.selectedimage = None;
                    changed.mode = crate::generated::ExploreMode::Gallery;
                }
            }
            model.install_explore_snapshot(changed).unwrap();
            let mut restored = original;
            restored.revision += 2;
            model.install_explore_snapshot(restored).unwrap();
            assert!(model.selected_detail_source().is_none());
        }
    }

    #[test]
    fn explore_draw_and_upscale_follow_installed_pixel_changes_only() {
        use crate::generated::{ExploreClassSelection, ExploreClassSelectionMode, ExploreOverlay};
        let changes: [fn(&mut ExploreOverlay); 4] = [
            |overlay| overlay.showboxes = !overlay.showboxes,
            |overlay| overlay.showmasks = !overlay.showmasks,
            |overlay| overlay.showkeypoints = !overlay.showkeypoints,
            |overlay| overlay.classselection.classes.truncate(1),
        ];
        for change in changes {
            let mut model = bootstrapped();
            model
                .explore
                .snapshot
                .as_mut()
                .unwrap()
                .overlay
                .classselection = ExploreClassSelection {
                mode: ExploreClassSelectionMode::Subset,
                classes: vec![1, 4],
            };
            let request = draw_completed_explore_upscale(&mut model);
            let mut changed = model.explore.snapshot.clone().unwrap();
            let original = changed.overlay.clone();
            changed.revision += 1;
            changed.overlay.showlabels = !changed.overlay.showlabels;
            assert_ne!(changed.overlay, original);
            assert!(changed.overlay.same_pixels(&original));
            model.install_explore_snapshot(changed.clone()).unwrap();
            assert_eq!(
                model.foreground_visual(),
                Some(PresentationSourceKind::Upscale)
            );
            assert_eq!(model.displayed_upscale_kernel(), Some(request.kernel));
            assert_eq!(model.requested_upscale.as_ref(), Some(&request));

            model.explore.requested_selection = Some(4);
            assert!(model.viewer_base_source().is_none());
            model.explore.requested_selection = None;
            change(&mut changed.overlay);
            assert!(!changed.overlay.same_pixels(&original));
            changed.revision -= 1;
            model.install_explore_snapshot(changed.clone()).unwrap();
            assert_eq!(
                model.foreground_visual(),
                Some(PresentationSourceKind::Upscale)
            );
            assert_eq!(model.displayed_upscale_kernel(), Some(request.kernel));

            changed.revision += 2;
            model.install_explore_snapshot(changed.clone()).unwrap();
            assert_eq!(
                model.foreground_visual(),
                Some(PresentationSourceKind::Explore)
            );
            assert!(model.viewer_base_source().is_none());
            assert!(model.current_upscale().is_none());
            assert_eq!(model.requested_upscale.as_ref(), Some(&request));
            let next = crate::generated::ExploreImageMetadata::fixture(
                &changed,
                visual_frame(PresentationSourceKind::Explore, 8),
            );
            draw_surface(offer_explore(&next, 32));
            assert_eq!(model.viewer_base_source().unwrap().0, next.frame);
            assert_eq!(
                model.requested_upscale.as_ref().unwrap().kernel,
                request.kernel
            );
            presentation_surface::clear_drawn_detail();
        }
    }

    #[test]
    fn dataset_replacement_retires_upscale_even_when_frame_numbers_repeat() {
        for change in 0..3 {
            let mut model = bootstrapped();
            if change == 0 {
                select_upscale_source(&mut model, crate::generated::UpscaleKernel::Default);
            } else {
                draw_completed_explore_upscale(&mut model);
            }
            let mut replacement = model.explore.snapshot.clone().unwrap();
            replacement.revision += 1;
            match change {
                0 => replacement.dataset.identity += 1,
                1 => replacement.selectedimage = Some(4),
                _ => replacement.mode = crate::generated::ExploreMode::Gallery,
            }
            model.install_explore_snapshot(replacement).unwrap();
            assert!(model.requested_upscale.is_none());
            assert!(model.sent_upscale.is_none());
            assert_eq!(
                model.foreground_visual(),
                Some(PresentationSourceKind::Explore)
            );
            assert!(model.current_upscale().is_none());
            presentation_surface::clear_drawn_detail();
        }
    }

    #[test]
    fn upscale_failed_admission_can_be_explicitly_retried_without_retrying_automatically() {
        let mut model = bootstrapped();
        select_upscale_source(&mut model, crate::generated::UpscaleKernel::Default);
        let request = model.requested_upscale.clone().unwrap();
        model.sent_upscale = Some(request.clone());
        let correlation = model
            .begin_intent(ApplicationIntentEndpoint::UpscaleStart)
            .unwrap();
        let mut failed = model.upscale_snapshot.clone().unwrap();
        failed.revision += 1;
        failed.ready = false;
        failed.busy = false;
        model.reduce_event(ApplicationEvent::UpscaleUpscaleFailed(
            crate::generated::UpscaleFailed {
                request: Some(request.clone()),
                snapshot: failed,
                detail: "model unavailable".into(),
                kind: crate::generated::UpscaleFailureKind::Unavailable,
            },
        ));
        assert!(model.requested_upscale.is_none());
        assert!(model.sent_upscale.is_none());
        // The admitted reply still settles its correlation; retry is a later user intent.
        let reply = model.upscale_snapshot.clone().unwrap();
        model.reduce_reply(correlation, Ok(ApplicationReply::UpscaleStart(reply)));
        model.request_upscale(request.clone());
        assert_eq!(model.requested_upscale, Some(request));
        assert!(model.sent_upscale.is_none());
    }

    #[test]
    fn presentation_failure_keeps_native_source_selected_until_explicit_recovery() {
        let mut model = bootstrapped();
        model.set_foreground_feature(FeatureId::Live);
        let mut live = model.live_snapshot.clone().unwrap();
        live.revision += 1;
        live.running = true;
        live.completedframes += 1;
        let first = model
            .reduce_event(ApplicationEvent::LiveLiveChanged(
                crate::generated::LiveChanged {
                    snapshot: live.clone(),
                },
            ))
            .unwrap();
        let selection = model
            .begin_intent(ApplicationIntentEndpoint::PresentationSelect)
            .unwrap();
        model.record_presentation_sent(first);
        assert!(
            model
                .reduce_reply(
                    selection,
                    Err(ApplicationError {
                        category: ApplicationErrorCategory::Failed,
                        detail: "copy failed".into(),
                    }),
                )
                .is_none()
        );
        live.revision += 1;
        live.completedframes += 1;
        assert_eq!(
            model.reduce_event(ApplicationEvent::LiveLiveChanged(
                crate::generated::LiveChanged {
                    snapshot: live.clone()
                }
            )),
            None
        );
    }

    #[test]
    fn reconnect_bootstrap_rederives_foreground_presentation() {
        let snapshots = || {
            crate::generated::application_snapshot_defaults()
                .unwrap()
                .into_iter()
                .map(|fact| match fact.value {
                    ApplicationSnapshot::Settings(mut snapshot) => {
                        snapshot.settingsstate.currentview = FeatureId::Explore;
                        ApplicationSnapshot::Settings(snapshot)
                    }
                    ApplicationSnapshot::Explore(mut snapshot) => {
                        snapshot.revision = 7;
                        snapshot.ready = true;
                        ApplicationSnapshot::Explore(snapshot)
                    }
                    snapshot => snapshot,
                })
                .collect()
        };
        let mut model = ApplicationModel::default();
        model
            .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, snapshots())
            .unwrap();
        model.set_foreground_feature(FeatureId::Explore);
        let frame = model.presentation_refresh().expect("Explore foreground");
        model.record_presentation_sent(frame);
        assert!(model.presentation_refresh().is_none());
        model.peer_disconnected(UiError::transport("reconnect"));
        model
            .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, snapshots())
            .unwrap();
        model.set_foreground_feature(FeatureId::Explore);
        assert_eq!(
            model.presentation_refresh(),
            crate::generated::registered_presentation_source(PresentationSourceKind::Explore)
        );
    }

    #[test]
    fn logical_observations_never_authorize_or_replace_graphics_metadata() {
        use crate::presentation_surface::metadata;
        for cached_revision in [1, 3, 19] {
            crate::presentation_surface::reset_test_releases();
            let (mut model, frame) = explore_presentation();
            let immutable = metadata::product(frame).unwrap();
            let current = model.explore.snapshot.as_mut().unwrap();
            current.revision += cached_revision;
            current.dataset.identity += 1;
            assert_eq!(metadata::product(frame), Some(immutable.clone()));
            model.presentation = None;
            model.peer_disconnected(UiError::transport("graphics remains bound"));
            assert_eq!(metadata::product(frame), Some(immutable));
        }
    }

    #[test]
    fn route_selection_precedes_the_first_graphics_product() {
        let mut model = bootstrapped();
        model.set_foreground_feature(FeatureId::Predict);
        let source = model.presentation_refresh().unwrap();
        assert_eq!(source.kind, PresentationSourceKind::Predict);
        model.record_presentation_sent(source);
        assert!(model.presentation_refresh().is_none());
    }

    #[test]
    fn reconnect_requests_the_foreground_product_even_when_native_completion_matches() {
        let mut model = bootstrapped();
        model.set_foreground_feature(FeatureId::Explore);
        let frame = visual_frame(PresentationSourceKind::Explore, 4);
        {
            let explore = model.explore.snapshot.as_mut().unwrap();
            explore.ready = true;
            explore.revision = 7;
            explore.selectedimage = Some(4);
        }
        model.connection = ConnectionState::Connected;
        model.record_presentation_sent(frame.source.clone());
        assert!(model.presentation_refresh().is_none());
        assert_eq!(model.presentation_recovery_refresh(), Some(frame.source));
    }

    #[test]
    fn selected_product_refresh_coalesces_pending_frames() {
        let mut model = bootstrapped();
        model.set_foreground_feature(FeatureId::Explore);
        let mut explore = model.explore.snapshot.clone().unwrap();
        explore.revision += 1;
        explore.ready = true;
        let first = model
            .reduce_event(ApplicationEvent::ExploreExploreChanged(
                crate::generated::ExploreChanged {
                    snapshot: explore.clone(),
                },
            ))
            .unwrap();
        let selection = model
            .begin_intent(ApplicationIntentEndpoint::PresentationSelect)
            .unwrap();
        model.record_presentation_sent(first.clone());
        explore.revision += 1;
        explore.selectedimage = Some(2);
        assert!(
            model
                .reduce_event(ApplicationEvent::ExploreExploreChanged(
                    crate::generated::ExploreChanged {
                        snapshot: explore.clone(),
                    },
                ))
                .is_none()
        );
        let mut admitted = model.presentation.clone().unwrap();
        admitted.revision += 1;
        admitted.selected = first;
        assert_eq!(
            model.reduce_reply(
                selection,
                Ok(ApplicationReply::PresentationSelect(admitted)),
            ),
            None
        );
        assert_eq!(
            model.explore.snapshot.as_ref().unwrap().selectedimage,
            explore.selectedimage
        );
    }

    #[test]
    fn explore_filter_detail_selection_navigation_and_viewport_refresh_foreground() {
        let mut model = bootstrapped();
        model.set_foreground_feature(FeatureId::Explore);
        let mut explore = model.explore.snapshot.clone().unwrap();
        explore.ready = true;
        for revision in 1..=5 {
            explore.revision += 1;
            match revision {
                1 => explore.filter.minimuminstances = 2,
                2 => {
                    explore.mode = crate::generated::ExploreMode::Detail;
                    explore.selectedimage = Some(1);
                }
                3 => explore.selectedimage = Some(2),
                4 => explore.selectedimage = Some(1),
                5 => explore.viewport.firstrow = 3,
                _ => unreachable!(),
            }
            let refresh = model.reduce_event(ApplicationEvent::ExploreExploreChanged(
                crate::generated::ExploreChanged {
                    snapshot: explore.clone(),
                },
            ));
            assert_eq!(refresh.is_some(), revision == 1);
            assert_eq!(
                model.explore.snapshot.as_ref().unwrap().revision,
                explore.revision
            );
            if let Some(frame) = refresh {
                model.record_presentation_sent(frame);
            }
        }
    }

    #[test]
    fn annotation_command_rejects_conflicting_logical_state() {
        let mut model = bootstrapped();
        let mut current = model.annotation.snapshot.clone().unwrap();
        current.revision += 2;
        current.uirevision = current.revision;
        current.ready = true;
        model.annotation.install_snapshot(current.clone()).unwrap();
        let mut invalid = current.clone();
        invalid.uirevision += 1;
        assert!(model.annotation.install_snapshot(invalid).is_err());
        assert_eq!(model.annotation.snapshot.as_ref(), Some(&current));
    }

    #[test]
    fn predict_and_upscale_keep_typed_private_source_continuity() {
        crate::presentation_surface::reset_test_releases();
        let mut model = bootstrapped();
        let mut predict = model.predict_snapshot.clone().unwrap();
        predict.revision += 1;
        predict.operation.generationfrontier = 1;
        predict.operation.terminal.generation = 1;
        predict.operation.terminal.outcome = ComputeOperationOutcome::Succeeded;
        model.set_foreground_feature(FeatureId::Predict);
        assert_eq!(
            model.reduce_event(ApplicationEvent::PredictPredictChanged(
                crate::generated::PredictChanged {
                    snapshot: predict.clone()
                }
            )),
            crate::generated::registered_presentation_source(PresentationSourceKind::Predict)
        );
        for (page, kind) in [
            (FeatureId::Predict, PresentationSourceKind::Predict),
            (FeatureId::Live, PresentationSourceKind::Live),
        ] {
            let source = visual_frame(kind, 1);
            let mut camera_read = None;
            let document = match kind {
                PresentationSourceKind::Predict => {
                    let snapshot = model.predict_snapshot.as_mut().unwrap();
                    let mut image =
                        crate::generated::PredictImageMetadata::fixture(snapshot, source.clone());
                    image.contentidentity = 1;
                    let document = image.document.clone();
                    draw_surface(product_surface(
                        &source,
                        presentation_surface::metadata::encode_product(
                            crate::generated::ApplicationSystem::Predict,
                            image,
                        ),
                        None,
                        10,
                    ));
                    document
                }
                PresentationSourceKind::Live => {
                    let snapshot = model.live_snapshot.as_mut().unwrap();
                    snapshot.capture.source = crate::generated::LiveSource::VideoDevice;
                    snapshot.capture.mode = crate::generated::LiveCaptureMode::Processing;
                    snapshot.capture.sourceextent = source.extent.clone();
                    snapshot.capture.committed = source.content.clone();
                    let image = live_image(snapshot, source.revision, false);
                    let document = image.document.clone();
                    let surface = live_surface(&image, 1);
                    assert!(crate::presentation_surface::accept_publication(
                        surface.frame.unwrap()
                    ));
                    camera_read = Some(crate::presentation_surface::test_sample_read(
                        surface.frame.unwrap(),
                    ));
                    model.set_drawable_live(Some(surface));
                    presentation_surface::record_workspace_draw(
                        surface,
                        presentation_surface::Placement::Contain,
                    );
                    document
                }
                _ => unreachable!(),
            };
            model.set_foreground_feature(page);
            let mut upscale = model.upscale_snapshot.clone().unwrap();
            model.request_upscale(crate::generated::UpscaleRequest {
                source: source.clone(),
                document,
                kernel: upscale.kernel,
            });
            upscale.revision += 1;
            upscale.ready = true;
            upscale.methods[0].available = true;
            upscale.methods[0].completed = model.requested_upscale.clone();
            assert_eq!(
                model.reduce_event(ApplicationEvent::UpscaleUpscaleChanged(
                    crate::generated::UpscaleChanged {
                        snapshot: upscale.clone(),
                    },
                )),
                crate::generated::registered_presentation_source(PresentationSourceKind::Upscale)
            );
            assert_eq!(model.current_upscale(), Some(&upscale));
            assert!(
                crate::generated::registered_presentation_source(PresentationSourceKind::Upscale)
                    .is_some()
            );
            if kind == PresentationSourceKind::Live {
                model.record_presentation_sent(
                    crate::generated::registered_presentation_source(
                        PresentationSourceKind::Upscale,
                    )
                    .unwrap(),
                );
                drop(camera_read);
                model.set_drawable_live(None);
                assert!(model.viewer_upscale_request(upscale.kernel).is_none());
                assert!(model.viewer_annotation_request(page).is_none());
                assert_eq!(model.current_upscale(), Some(&upscale));
                assert!(model.presentation_refresh().is_none());
                let newer = live_image(model.live_snapshot.as_ref().unwrap(), 2, false);
                live_surface(&newer, 12);
                assert!(model.current_upscale().is_none());
            }
        }
        crate::presentation_surface::reset_test_releases();
    }

    #[test]
    fn delayed_upscale_cannot_reselect_another_image_kernel_or_page() {
        let mut model = bootstrapped();
        let source = select_upscale_source(&mut model, crate::generated::UpscaleKernel::RealPlksr);
        let mut upscale = model.upscale_snapshot.clone().unwrap();
        upscale.ready = true;
        upscale.kernel = crate::generated::UpscaleKernel::Default;
        model.upscale_snapshot = Some(upscale.clone());
        assert!(model.current_upscale().is_none());
        upscale.kernel = crate::generated::UpscaleKernel::RealPlksr;
        upscale.methods[2].available = true;
        upscale.methods[2].completed = model.requested_upscale.clone();
        model.upscale_snapshot = Some(upscale.clone());
        assert!(model.current_upscale().is_some());
        model.explore.requested_selection = Some(4);
        assert!(model.current_upscale().is_none());
        model.explore.requested_selection = None;
        let mut next = offered_explore();
        next.frame.cleanrevision += 1;
        offer_explore(&next, 12);
        assert!(model.current_upscale().is_none());
        next.frame = source;
        offer_explore(&next, 13);
        model.set_foreground_feature(FeatureId::Annotate);
        upscale.revision += 1;
        model.reduce_event(ApplicationEvent::UpscaleUpscaleChanged(
            crate::generated::UpscaleChanged { snapshot: upscale },
        ));
        assert_eq!(
            model.presentation_model.foreground(),
            Some(PresentationSourceKind::Annotation)
        );
        assert!(model.current_upscale().is_none());
    }

    #[test]
    fn every_upscale_mode_encodes_the_complete_selected_frame() {
        use crate::application_codec::IntoApplicationValue;

        let source = visual_frame(PresentationSourceKind::Explore, 19);
        let document = crate::generated::default_request_upscaleStartdocument().unwrap();
        for kernel in crate::generated::UPSCALE_KERNEL_VALUES.iter().copied() {
            let encoded = crate::generated::encode_upscale_Start(
                41,
                crate::generated::UpscaleRequest {
                    source: source.clone(),
                    kernel,
                    document: document.clone(),
                },
            );
            assert_eq!(encoded.endpoint, ApplicationIntentEndpoint::UpscaleStart);
            assert_eq!(encoded.record.correlation, 41);
            assert_eq!(encoded.record.fields.len(), 3);
            assert_eq!(
                encoded.record.fields[2].value,
                document.clone().into_application_value()
            );
            assert_eq!(
                encoded.record.fields[0].value,
                source.clone().into_application_value()
            );
            assert_eq!(
                encoded.record.fields[1].value,
                kernel.into_application_value()
            );
        }
    }

    #[test]
    fn predict_generation_retains_completed_frame_and_ignores_stale_failure() {
        let mut model = bootstrapped();
        let mut succeeded = model.predict_snapshot.clone().unwrap();
        succeeded.revision += 1;
        succeeded.operation.generationfrontier = 1;
        succeeded.operation.terminal.generation = 1;
        succeeded.operation.terminal.outcome = ComputeOperationOutcome::Succeeded;
        model.reduce_event(ApplicationEvent::PredictPredictChanged(
            crate::generated::PredictChanged {
                snapshot: succeeded,
            },
        ));
        let mut running = model.predict_snapshot.clone().unwrap();
        running.revision += 1;
        running.operation.generationfrontier = 2;
        running.operation.active = true;
        running.operation.terminal.generation = 2;
        running.operation.terminal.outcome = ComputeOperationOutcome::Running;
        model.reduce_event(ApplicationEvent::PredictPredictChanged(
            crate::generated::PredictChanged {
                snapshot: running.clone(),
            },
        ));
        assert!(
            crate::generated::registered_presentation_source(PresentationSourceKind::Predict)
                .is_some()
        );
        let mut newer = running.clone();
        newer.revision += 2;
        newer.operation.generationfrontier = 3;
        newer.operation.active = false;
        newer.operation.terminal.generation = 3;
        newer.operation.terminal.outcome = ComputeOperationOutcome::Succeeded;
        model.reduce_event(ApplicationEvent::PredictPredictChanged(
            crate::generated::PredictChanged { snapshot: newer },
        ));
        running.operation.active = false;
        running.revision += 1;
        running.operation.terminal.outcome = ComputeOperationOutcome::Failed;
        model.notices.dismiss_all();
        model.reduce_event(ApplicationEvent::PredictPredictFailed(
            crate::generated::PredictFailed {
                snapshot: running,
                detail: "stale failure".into(),
            },
        ));
        assert_eq!(
            model
                .predict_snapshot
                .as_ref()
                .unwrap()
                .operation
                .generationfrontier,
            3
        );
        assert!(model.notices.is_empty());
    }
    #[test]
    fn compact_predict_progress_preserves_labels_and_delayed_image_reconciliation() {
        use crate::generated::{PredictProgress, PredictProgressState};
        let mut model = bootstrapped();
        let mut baseline = model.predict_snapshot.clone().unwrap();
        baseline.revision = 10;
        baseline.operation.generationfrontier = 1;
        baseline.operation.active = true;
        baseline.operation.terminal.generation = 1;
        baseline.operation.terminal.outcome = ComputeOperationOutcome::Running;
        baseline.operation.progress.sequence = 1;
        baseline.operation.progress.completed = 1;
        baseline.operation.progress.total = 0;
        baseline.video = true;
        presentation_surface::reset_test_releases();
        let mut paired = crate::generated::PredictImageMetadata::fixture(
            &baseline,
            visual_frame(PresentationSourceKind::Predict, 4),
        );
        paired.contentidentity = 1_u64 << 40;
        let offer = |image: &crate::generated::PredictImageMetadata, transfer| {
            product_surface(
                &image.frame,
                presentation_surface::metadata::encode_product(
                    crate::generated::ApplicationSystem::Predict,
                    image.clone(),
                ),
                None,
                transfer,
            )
        };
        let observed = || {
            presentation_surface::metadata::offered::<crate::generated::PredictImageMetadata>()
                .unwrap()
        };
        let label = crate::generated::VisualObjectLabel {
            box_: crate::generated::AnnotationBox {
                first: crate::generated::AnnotationPoint { x: 0.0, y: 0.0 },
                second: crate::generated::AnnotationPoint { x: 4.0, y: 4.0 },
            },
            classreference: 0,
            classdomain: crate::generated::ClassReferenceDomain::Foreground,
            confidence: 0.75,
            authored: false,
            color: crate::generated::AnnotationColor {
                hue: 0.0,
                saturation: 1.0,
                value: 1.0,
            },
            name: "retained".into(),
            skeleton: crate::generated::VisualSkeleton {
                schema: crate::generated::ClassKeypointSchema {
                    names: Vec::new(),
                    skeleton: Vec::new(),
                    horizontalflip: Vec::new(),
                    okssigmas: Vec::new(),
                },
                joints: Vec::new(),
            },
        };
        paired.labels = vec![label; 4096];
        offer(&paired, 4);
        model.install_predict_snapshot(baseline.clone()).unwrap();
        let pointer = observed().labels.as_ptr();
        let mut progress = PredictProgressState::from(&baseline);
        progress.revision = 13;
        progress.operation.progress.sequence = 3;
        progress.operation.progress.completed = 3;
        model.reduce_event(ApplicationEvent::PredictPredictProgress(PredictProgress {
            snapshot: progress.clone(),
        }));
        assert!(model.notices.is_empty());
        assert_eq!(observed().labels.as_ptr(), pointer);
        model.reduce_event(ApplicationEvent::PredictPredictProgress(PredictProgress {
            snapshot: progress.clone(),
        }));
        assert!(model.notices.is_empty());
        assert_eq!(observed().labels.as_ptr(), pointer);
        let mut image = baseline.clone();
        image.revision = 12;
        image.operation.progress.sequence = 2;
        image.operation.progress.completed = 2;
        paired.frame = visual_frame(PresentationSourceKind::Predict, 5);
        paired.contentidentity += 1;
        offer(&paired, 5);
        model.install_predict_snapshot(image.clone()).unwrap();
        let installed = model.predict_snapshot.as_ref().unwrap();
        assert_eq!(installed.revision, 13);
        assert_eq!(installed.operation.progress.completed, 3);
        assert_eq!(observed().frame, paired.frame);
        assert_eq!(observed().contentidentity, paired.contentidentity);
        model.install_predict_snapshot(baseline).unwrap(); // delayed Start reply
        assert_eq!(observed().frame, paired.frame);
        let mut cancellation = image.clone();
        cancellation.revision = 14;
        cancellation.operation.terminal.outcome = ComputeOperationOutcome::CancellationRequested;
        model
            .install_predict_snapshot(cancellation.clone())
            .unwrap();
        assert_eq!(
            model
                .predict_snapshot
                .as_ref()
                .unwrap()
                .operation
                .progress
                .completed,
            3
        );
        model.reduce_event(ApplicationEvent::PredictPredictProgress(PredictProgress {
            snapshot: progress,
        }));
        assert_eq!(
            model
                .predict_snapshot
                .as_ref()
                .unwrap()
                .operation
                .terminal
                .outcome,
            ComputeOperationOutcome::CancellationRequested
        );
        cancellation.revision = 15;
        cancellation.operation.active = false;
        cancellation.operation.terminal.outcome = ComputeOperationOutcome::Cancelled;
        model
            .install_predict_snapshot(cancellation.clone())
            .unwrap();
        assert_eq!(observed().frame, paired.frame);
        assert!(model.notices.is_empty());
        let retained = model.predict_snapshot.clone();
        model.peer_disconnected(UiError::transport("reconnect"));
        assert_eq!(model.predict_snapshot, retained);
        assert!(!model.compute_stop_available(FeatureId::Predict));
        assert!(!model.predict_pause_available());
        assert!(
            model
                .begin_intent(ApplicationIntentEndpoint::PredictStart)
                .is_err()
        );
        // Reconnect replaces retained logical facts authoritatively, including a
        // lower revision; disconnected retention does not grant admission.
        let snapshots: Vec<_> = crate::generated::application_snapshot_defaults()
            .unwrap()
            .into_iter()
            .map(|fact| fact.value)
            .collect();
        let replacement = snapshots
            .iter()
            .find_map(|snapshot| match snapshot {
                crate::generated::ApplicationSnapshot::Predict(state) => Some(state.clone()),
                _ => None,
            })
            .unwrap();
        model
            .install_bootstrap(crate::generated::SCHEMA_FINGERPRINT, snapshots)
            .unwrap();
        assert_eq!(model.predict_snapshot, Some(replacement));
        assert!(
            model
                .begin_intent(ApplicationIntentEndpoint::PredictStart)
                .is_ok()
        );
    }
}

impl ApplicationModel {
    /// Order presentation updates by revision and associate failure notices with accepted state.
    fn install_presentation_snapshot(
        &mut self,
        value: PresentationState,
        failure: Option<String>,
    ) -> Result<Observation, UiError> {
        let observation = merge_presentation_snapshot(&mut self.presentation, value)?;
        if observation != Observation::Stale {
            self.notices.terminal(
                super::notices::Origin::Presentation,
                0,
                self.presentation
                    .as_ref()
                    .expect("installed Presentation snapshot")
                    .revision,
                || failure.map(UiError::presentation),
            );
        }
        Ok(observation)
    }
}
