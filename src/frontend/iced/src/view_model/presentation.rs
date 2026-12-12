use super::*;
use crate::generated::{LiveCaptureFacts, LiveCaptureMode, LiveFrameGeometry, LiveImageMetadata};
use crate::presentation_surface::{self, Surface};

#[derive(Debug, Clone, Copy, Default)]
pub(crate) enum GalleryPresentation {
    #[default]
    Inactive,
    Restoring,
    Unavailable,
}

#[derive(Debug, Clone, Default)]
pub(super) struct PresentationModel {
    foreground: Option<PresentationSourceKind>,
    gallery_presentation: GalleryPresentation,
    sent: Option<PresentationSourceIdentity>,
    drawable_live: Option<LiveDrawable>,
}

#[derive(Debug, Clone)]
struct LiveDrawable {
    surface: Surface,
    product: VisualFrame,
    input: std::sync::Arc<LiveImageMetadata>,
}

/// The physical product and its paired Live input, admitted together with the
/// current drawable. The drawable supplies the source for new upscale work.
pub(crate) struct LiveDraw<'a> {
    pub surface: Surface,
    pub product: VisualFrame,
    input: std::sync::Arc<LiveImageMetadata>,
    drawable: &'a LiveImageMetadata,
    held: bool,
}

impl<'a> LiveDraw<'a> {
    pub(crate) fn native(&self) -> Option<&LiveImageMetadata> {
        (self.product == self.input.frame).then_some(self.input.as_ref())
    }

    pub(crate) fn held(&self) -> Option<&LiveImageMetadata> {
        self.native().filter(|_| self.held)
    }

    pub(crate) fn base_source(
        &self,
    ) -> (&'a VisualFrame, &'a crate::generated::VisualDocumentFacts) {
        (&self.drawable.frame, &self.drawable.document)
    }
}

impl PresentationModel {
    pub(super) fn foreground(&self) -> Option<PresentationSourceKind> {
        self.foreground
    }

    pub(super) fn clear_sent(&mut self) {
        self.sent = None;
    }

    fn select(&mut self, foreground: Option<PresentationSourceKind>) {
        if self.foreground != foreground {
            self.foreground = foreground;
            self.clear_sent();
        }
    }

    fn refresh(&mut self, frame: Option<VisualFrame>) -> Option<VisualFrame> {
        let Some(frame) = frame else {
            self.clear_sent();
            return None;
        };
        if self.sent.as_ref().is_some_and(|sent| sent != &frame.source) {
            self.clear_sent();
        }
        (self.sent.as_ref() != Some(&frame.source)).then_some(frame)
    }

    fn sent(&mut self, frame: VisualFrame) {
        self.sent = Some(frame.source);
    }
}

fn matching_live_preview(capture: &LiveCaptureFacts, frame: &LiveFrameGeometry) -> bool {
    frame.preview
        && frame.source == capture.source
        && frame.identity == capture.identity
        && frame.sourceextent == capture.sourceextent
}

fn matching_live_image(state: &LiveSnapshot, image: &LiveImageMetadata) -> bool {
    if image.capture.preview {
        return false;
    }
    if state.running {
        image.capture.source == state.capture.source
            && image.capture.identity == state.capture.identity
            && image.capture.sourceextent == state.capture.sourceextent
            && image.capture.sampled == state.capture.committed
    } else {
        image.frame == state.frame
    }
}

fn held_live_image(state: &LiveSnapshot, image: &LiveImageMetadata) -> bool {
    state.hold == crate::generated::LiveHoldPhase::Held
        && state.heldselection != 0
        && image.analyzed
        && state.heldframe.as_ref() == Some(&image.frame)
        && state.frame == image.frame
}

impl ApplicationModel {
    pub(crate) fn gallery_presentation(&self) -> GalleryPresentation {
        self.presentation_model.gallery_presentation
    }

    pub(crate) fn set_gallery_presentation(&mut self, presentation: GalleryPresentation) {
        self.presentation_model.gallery_presentation = presentation;
    }

    pub(crate) fn foreground_visual(&self) -> Option<PresentationSourceKind> {
        self.presentation_model.foreground()
    }

    pub(crate) fn selected_detail_source(&self) -> Option<crate::generated::AnnotationOpen> {
        let snapshot = self.explore.snapshot.as_ref()?;
        (snapshot.mode == crate::generated::ExploreMode::Detail
            && snapshot.selectedimage.is_some()
            && self
                .explore
                .requested_selection
                .is_none_or(|image| snapshot.selectedimage == Some(image))
            && Self::valid_visual_source(&snapshot.frame).is_some())
        .then(|| {
            let mut surface = crate::presentation_surface::Surface::empty();
            surface.width = snapshot.frame.extent.width;
            surface.height = snapshot.frame.extent.height;
            surface.configure_original(
                &snapshot.frame,
                &snapshot.frame,
                snapshot.detail.showoriginaldimensions,
            );
            surface.annotation_request(&snapshot.frame)
        })
    }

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

    pub(crate) fn live_preview_matches(&self) -> bool {
        self.presentation_model
            .drawable_live
            .as_ref()
            .is_some_and(|image| self.live_preview_for(image.surface, &image.input))
    }

    pub(crate) fn live_preview_for(&self, surface: Surface, candidate: &LiveImageMetadata) -> bool {
        let Some(snapshot) = self.live_snapshot.as_ref() else {
            return false;
        };
        snapshot.running
            && snapshot.capture.mode == LiveCaptureMode::Editing
            && matching_live_preview(&snapshot.capture, &candidate.capture)
            && presentation_surface::matches_drawn_preview(surface, candidate)
    }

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

    pub(crate) fn live_processing_repaint(&self, paired: Option<&LiveImageMetadata>) -> bool {
        let Some(state) = self.live_snapshot.as_ref().filter(|state| state.running) else {
            return false;
        };
        if state.hold != crate::generated::LiveHoldPhase::Held {
            return true;
        }
        // A native edit can start before there is a replacement graphics offer.
        // Only the incumbent for this held selection owns that interim repaint.
        !state.cancellationrequested && paired.is_some_and(|image| {
            matching_live_image(state, image)
                && held_live_image(state, image)
                && (state.assistpending
                    || (state.viewfailure.is_empty() && state.view.revision > image.view.revision))
        })
    }

    fn live_receiver_snapshot(&self) -> Option<&LiveSnapshot> {
        self.live_snapshot.as_ref().filter(|state| {
            !self.has_pending(ApplicationIntentEndpoint::LiveStart)
                && !self.live_crop_changing()
                && (!state.running || state.capture.mode == LiveCaptureMode::Processing)
        })
    }

    /// The renderer admits this geometry with its exact drawn publication.
    /// Newer frames and physical slot reuse do not invalidate rectangle input;
    /// capture changes and selection of a derived product still do.
    pub(crate) fn live_region_mapping(
        &self,
    ) -> Option<(crate::generated::LiveSpatialBinding, VisualFrame)> {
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
        let input = drawn?;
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
        (native && capture).then(|| (input.capture.spatial_binding(), input.frame.clone()))
    }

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

    pub(crate) fn viewer_annotation_request(
        &self,
        page: FeatureId,
    ) -> Option<crate::generated::AnnotationOpen> {
        if page == FeatureId::Live {
            let draw = self.live_draw()?;
            return Some(draw.surface.annotation_request(&draw.product));
        }
        presentation_surface::viewer_annotation_request()
    }

    pub(crate) fn viewer_base_source(
        &self,
    ) -> Option<(&VisualFrame, &crate::generated::VisualDocumentFacts)> {
        self.viewer_base_for(self.requested_upscale.as_ref())
    }

    fn viewer_base_for(
        &self,
        selected: Option<&crate::generated::UpscaleRequest>,
    ) -> Option<(&VisualFrame, &crate::generated::VisualDocumentFacts)> {
        let kind = match self.foreground_visual() {
            Some(PresentationSourceKind::Upscale) => {
                selected.map(|request| request.source.source.kind)
            }
            foreground => foreground,
        };
        if kind == Some(PresentationSourceKind::Predict) {
            let snapshot = self.predict_snapshot.as_ref()?;
            return Self::valid_visual_source(&snapshot.frame)
                .map(|_| (&snapshot.frame, &snapshot.document));
        }
        if kind == Some(PresentationSourceKind::Live) {
            return Some(self.live_draw()?.base_source());
        }
        if kind == Some(PresentationSourceKind::Validation) {
            let snapshot = self
                .workflow
                .validation
                .as_ref()
                .filter(|value| value.detail)?;
            return Self::valid_visual_source(&snapshot.frame)
                .map(|_| (&snapshot.frame, &snapshot.document));
        }
        let snapshot = self.explore.snapshot.as_ref()?;
        (snapshot.mode == crate::generated::ExploreMode::Detail
            && snapshot.selectedimage.is_some()
            && self
                .explore
                .requested_selection
                .is_none_or(|image| snapshot.selectedimage == Some(image)))
        .then_some((&snapshot.frame, &snapshot.document))
    }
    pub(crate) fn viewer_native_kind(&self) -> PresentationSourceKind {
        self.requested_upscale
            .as_ref()
            .map_or(PresentationSourceKind::Explore, |request| {
                request.source.source.kind
            })
    }
    pub(crate) fn viewer_upscale_request(
        &self,
        kernel: crate::generated::UpscaleKernel,
    ) -> Option<crate::generated::UpscaleRequest> {
        let (source, document) = self.viewer_base_source()?;
        self.upscale_available_for(Some(source))
            .then(|| crate::generated::UpscaleRequest {
                source: source.clone(),
                document: document.clone(),
                kernel,
            })
    }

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

    pub fn request_upscale(&mut self, request: crate::generated::UpscaleRequest) {
        let completed = self.current_upscale_for(&request).is_some();
        self.install_upscale_request(request, completed);
    }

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

    pub fn displayed_upscale_kernel(&self) -> Option<crate::generated::UpscaleKernel> {
        let (source, document) = self.viewer_base_source()?;
        let (surface, _) = presentation_surface::drawn_detail()?;
        self.upscale_kernel_for_draw(source, document, surface)
    }

    pub(crate) fn upscale_kernel_for_draw(
        &self,
        source: &VisualFrame,
        document: &crate::generated::VisualDocumentFacts,
        surface: Surface,
    ) -> Option<crate::generated::UpscaleKernel> {
        let drawn = surface.frame?;
        let upscale = self.upscale_snapshot.as_ref()?;
        upscale
            .methods
            .iter()
            .zip(crate::generated::UPSCALE_KERNEL_VALUES.iter().copied())
            .find_map(|(method, kernel)| {
                (method.available
                    && method.completed.as_ref().is_some_and(|request| {
                        &request.source == source
                            && &request.document == document
                            && request.kernel == kernel
                    })
                    && drawn.matches_content(&method.frame))
                .then_some(kernel)
            })
    }

    pub(crate) fn viewer_upscale_busy(&self) -> bool {
        self.requested_upscale.as_ref().is_some_and(|request| {
            self.upscale_snapshot
                .as_ref()
                .is_some_and(|state| state.busy && state.pending.as_ref() == Some(request))
        })
    }

    pub fn current_upscale(&self) -> Option<&crate::generated::UpscaleSnapshot> {
        self.current_upscale_for(self.requested_upscale.as_ref()?)
    }

    fn current_upscale_for(
        &self,
        request: &crate::generated::UpscaleRequest,
    ) -> Option<&crate::generated::UpscaleSnapshot> {
        // A stopped Live product remains selected while its GPU publications
        // turn over. Draw custody gates new receiver actions, not the lifetime
        // of an already accepted derived result.
        let (source, document) = if request.source.source.kind == PresentationSourceKind::Live
            && let Some(state) = self.live_receiver_snapshot().filter(|state| !state.running)
        {
            (&state.frame, &state.document)
        } else {
            self.viewer_base_for(Some(request))?
        };
        if Self::valid_visual_source(source).is_none()
            || source != &request.source
            || document != &request.document
        {
            return None;
        }
        self.completed_upscale(request)
    }

    fn completed_upscale(
        &self,
        request: &crate::generated::UpscaleRequest,
    ) -> Option<&crate::generated::UpscaleSnapshot> {
        let upscale = self.upscale_snapshot.as_ref()?;
        (upscale.ready
            && upscale.kernel == request.kernel
            && upscale.input == request.source
            && upscale.methods.iter().any(|method| {
                method.available
                    && method.completed.as_ref() == Some(request)
                    && method.frame == upscale.frame
            }))
        .then_some(upscale)
    }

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
        let expected = match self.presentation_model.foreground()? {
            PresentationSourceKind::Explore => &explore.frame,
            PresentationSourceKind::Upscale => &self.current_upscale()?.frame,
            _ => return None,
        };
        Self::valid_visual_source(expected).map(|_| expected.clone())
    }
    pub fn valid_visual_source(frame: &VisualFrame) -> Option<PresentationSourceIdentity> {
        (frame.source.kind != PresentationSourceKind::None
            && frame.source.instance != 0
            && frame.extent.width != 0
            && frame.extent.height != 0
            && frame.revision != 0)
            .then(|| frame.source.clone())
    }

    pub(super) fn frame_for(&self, kind: PresentationSourceKind) -> Option<&VisualFrame> {
        if kind == PresentationSourceKind::Explore && self.explore_stopping() {
            return None;
        }
        if kind == PresentationSourceKind::Upscale && self.current_upscale().is_none() {
            return None;
        }
        self.frame_observation_for(kind)
            .map(|observation| observation.frame)
            .filter(|frame| Self::valid_visual_source(frame).is_some())
    }

    pub(crate) fn frame_observation_for(
        &self,
        kind: PresentationSourceKind,
    ) -> Option<crate::generated::ApplicationVisualObservation<'_>> {
        crate::generated::ApplicationVisualSnapshots {
            explore: self.explore.snapshot.as_ref(),
            annotation: self.annotation.snapshot.as_ref(),
            live: self.live_snapshot.as_ref(),
            upscale: self.upscale_snapshot.as_ref(),
            predict: self.predict_snapshot.as_ref(),
            validation: self.workflow.validation.as_ref(),
        }
        .observe(kind)
    }

    pub fn source_for(&self, kind: PresentationSourceKind) -> Option<PresentationSourceIdentity> {
        self.frame_for(kind).map(|frame| frame.source.clone())
    }

    pub(super) fn page_visual_source(page: FeatureId) -> Option<PresentationSourceKind> {
        match page {
            FeatureId::Validate => Some(PresentationSourceKind::Validation),
            FeatureId::Predict => Some(PresentationSourceKind::Predict),
            FeatureId::Live => Some(PresentationSourceKind::Live),
            FeatureId::Explore => Some(PresentationSourceKind::Explore),
            FeatureId::Annotate => Some(PresentationSourceKind::Annotation),
            FeatureId::Train | FeatureId::Export => None,
        }
    }

    pub(crate) fn set_foreground_visual(&mut self, foreground: Option<PresentationSourceKind>) {
        self.presentation_model.select(foreground);
    }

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

    pub(crate) fn abandon_viewer(&mut self) {
        self.requested_upscale = None;
        self.sent_upscale = None;
        self.explore.requested_selection = None;
        self.explore.desired_selection = None;
    }

    pub(crate) fn invalidate_presentation_selection(&mut self) {
        self.presentation_model.clear_sent();
    }

    pub fn presentation_refresh(&mut self) -> Option<VisualFrame> {
        if self.connection != ConnectionState::Connected
            || self.has_pending(ApplicationIntentEndpoint::PresentationSelect)
        {
            return None;
        }
        let foreground = self.presentation_model.foreground();
        let frame = foreground.and_then(|kind| self.frame_for(kind)).cloned();
        self.presentation_model.refresh(frame)
    }

    pub fn presentation_recovery_refresh(&self) -> Option<VisualFrame> {
        let kind = self.presentation_model.foreground()?;
        self.frame_for(kind).cloned()
    }

    pub fn record_presentation_sent(&mut self, frame: VisualFrame) {
        if self
            .presentation_model
            .foreground()
            .and_then(|kind| self.frame_for(kind))
            == Some(&frame)
        {
            self.presentation_model.sent(frame);
        }
    }
}

impl crate::generated::PresentationApplicationProjection<UiError> for ApplicationModel {
    fn project_presentation_snapshot(&mut self, value: PresentationState) -> Result<(), UiError> {
        self.install_presentation_snapshot(value).map(|_| ())
    }

    fn project_presentation_event(&mut self, event: ApplicationEvent) {
        match event {
            ApplicationEvent::PresentationPresentationFailed(value) => {
                let generation = value.snapshot.revision;
                match self.install_presentation_snapshot(value.snapshot) {
                    Err(error) => {
                        self.report_error(crate::view_model::notices::Origin::Protocol, error)
                    }
                    Ok(Observation::Stale) => {}
                    Ok(Observation::Installed | Observation::Current) => {
                        self.notices.terminal(
                            super::notices::Origin::Presentation,
                            0,
                            generation,
                            || Some(UiError::presentation(value.detail)),
                        );
                    }
                }
            }
            _ => unreachable!("generated Presentation dispatch supplied another system event"),
        }
    }

    fn project_presentation_reply(&mut self, _correlation: u64, reply: ApplicationReply) {
        let ApplicationReply::PresentationSelect(snapshot) = reply else {
            unreachable!("generated Presentation dispatch supplied another system reply");
        };
        if let Err(error) = self.install_presentation_snapshot(snapshot) {
            self.report_error(crate::view_model::notices::Origin::Protocol, error);
        }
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
            state.frame = preview.frame.clone();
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
            assert_eq!(model.viewer_base_source().unwrap().0, &crop.frame);
            state.capture.identity.session += 1;
            model.live_snapshot = Some(state.clone());
            assert!(model.viewer_base_source().is_none());

            // Stop restores an independently retained exact product from an older session.
            state.running = false;
            state.frame = crop.frame.clone();
            model.live_snapshot = Some(state);
            assert_eq!(model.viewer_base_source().unwrap().0, &crop.frame);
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
            assert_eq!(model.viewer_base_source().unwrap().0, &crop.frame);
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
        explore.frame = source.clone();
        model.requested_upscale = Some(crate::generated::UpscaleRequest {
            source: source.clone(),
            kernel,
            document: explore.document.clone(),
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
                    model.workflow.validation.as_mut().unwrap().frame =
                        visual_frame(PresentationSourceKind::Validation, 8);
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
                        document: model.explore.snapshot.as_ref().unwrap().document.clone(),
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
        let mut model = bootstrapped();
        let document = model.explore.snapshot.as_ref().unwrap().document.clone();
        let validation = model.workflow.validation.as_mut().unwrap();
        validation.detail = true;
        validation.selected = Some(crate::generated::ValidationSampleIdentity {
            generation: 7,
            datasetindex: 42,
        });
        validation.frame = visual_frame(PresentationSourceKind::Validation, 11);
        validation.document = document.clone();
        let source = validation.frame.clone();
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
        upscale.input = source;
        upscale.frame = visual_frame(PresentationSourceKind::Upscale, 12);
        upscale.methods[0].available = true;
        upscale.methods[0].completed = Some(request.clone());
        upscale.methods[0].frame = upscale.frame.clone();
        model.request_upscale(request);
        assert_eq!(
            model.foreground_visual(),
            Some(PresentationSourceKind::Upscale)
        );
        assert!(model.current_upscale().is_some());
        model.explore.snapshot.as_mut().unwrap().frame.revision += 1;
        assert!(model.current_upscale().is_some());
        model.workflow.validation.as_mut().unwrap().frame.revision += 1;
        assert!(model.current_upscale().is_none());
    }

    #[test]
    fn completed_method_requires_matching_draw_and_same_method_click_reselects_it() {
        let mut model = bootstrapped();
        let kernel = crate::generated::UpscaleKernel::ShiftLut;
        let source = select_upscale_source(&mut model, kernel);
        let request = model.requested_upscale.clone().unwrap();
        let upscale = model.upscale_snapshot.as_mut().unwrap();
        upscale.ready = true;
        upscale.kernel = kernel;
        upscale.input = source;
        upscale.frame = visual_frame(PresentationSourceKind::Upscale, 13);
        upscale.methods[1].available = true;
        upscale.methods[1].completed = Some(request.clone());
        upscale.methods[1].frame = upscale.frame.clone();
        let frame = upscale.frame.clone();
        crate::presentation_surface::clear_drawn_detail();
        model.sent_upscale = Some(request.clone());
        model.request_upscale(request.clone());
        assert_eq!(
            model.presentation_model.foreground(),
            Some(PresentationSourceKind::Upscale)
        );
        assert_eq!(model.sent_upscale, Some(request.clone()));
        assert_eq!(model.displayed_upscale_kernel(), None);
        let drawn = crate::presentation_surface::FrameReady {
            source_high: 0,
            source_low: 0,
            direct_sampling: false,
            high: 1,
            low: 2,
            layer: 0,
            slot: 0,
            content_session: crate::generated::presentation_source_session(frame.source.kind),
            content_sequence: frame.revision,
            presentation_revision: 31,
            content_width: frame.extent.width,
            content_height: frame.extent.height,
        };
        crate::presentation_surface::record_drawn_detail(
            physical_surface(drawn),
            [0, 0, frame.extent.width, frame.extent.height],
        );
        assert_eq!(model.displayed_upscale_kernel(), Some(kernel));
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
    fn dataset_replacement_retires_upscale_even_when_frame_numbers_repeat() {
        let mut model = bootstrapped();
        select_upscale_source(&mut model, crate::generated::UpscaleKernel::Default);
        let mut replacement = model.explore.snapshot.clone().unwrap();
        replacement.revision += 1;
        replacement.dataset.identity += 1;
        model.install_explore_snapshot(replacement, true).unwrap();
        assert!(model.requested_upscale.is_none());
        assert!(model.current_upscale().is_none());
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
        failed.input = request.source.clone();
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
    fn presentation_failure_suppresses_same_frame_and_releases_newer_frame() {
        let mut model = bootstrapped();
        model.set_foreground_feature(FeatureId::Live);
        let mut live = model.live_snapshot.clone().unwrap();
        live.revision += 1;
        live.running = true;
        live.completedframes += 1;
        live.frame = visual_frame(PresentationSourceKind::Live, 1);
        let first = model
            .reduce_event(ApplicationEvent::LiveLiveFrameCompleted((&live).into()))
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
        live.frame = visual_frame(PresentationSourceKind::Live, 2);
        assert_eq!(
            model.reduce_event(ApplicationEvent::LiveLiveFrameCompleted((&live).into(),)),
            Some(visual_frame(PresentationSourceKind::Live, 2))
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
                        snapshot.frame = visual_frame(PresentationSourceKind::Explore, 4);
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
            Some(visual_frame(PresentationSourceKind::Explore, 4))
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
            current.revision += 10;
            current.frame.revision = cached_revision;
            current.dataset.identity += 1;
            assert_eq!(metadata::product(frame), Some(immutable.clone()));
            model.presentation = None;
            model.peer_disconnected(UiError::transport("graphics remains bound"));
            assert_eq!(metadata::product(frame), Some(immutable));
        }
    }

    #[test]
    fn predict_observation_retains_native_metadata_revision() {
        let mut model = bootstrapped();
        let mut snapshot = model.predict_snapshot.clone().unwrap();
        snapshot.revision = 10;
        snapshot.operation.generationfrontier = 1;
        snapshot.operation.terminal.generation = 1;
        snapshot.operation.terminal.outcome = ComputeOperationOutcome::Succeeded;
        snapshot.frame = visual_frame(PresentationSourceKind::Predict, 4);
        model.install_predict_snapshot(snapshot.clone()).unwrap();
        snapshot.revision = 12;
        model.install_predict_snapshot(snapshot.clone()).unwrap();
        let observation = model
            .frame_observation_for(PresentationSourceKind::Predict)
            .unwrap();
        assert_eq!(observation.frame, &snapshot.frame);
        assert_eq!(observation.snapshotrevision, snapshot.frame.revision);
        assert_eq!(
            model.install_predict_snapshot(snapshot.clone()).unwrap(),
            super::super::reduction::Observation::Current
        );
        let mut conflict = snapshot.clone();
        conflict.operation.progress.completed += 1;
        assert!(model.install_predict_snapshot(conflict).is_err());
        let mut conflict = snapshot.clone();
        conflict.frame.revision += 1;
        assert!(model.install_predict_snapshot(conflict).is_err());
        assert_eq!(model.predict_snapshot.as_ref(), Some(&snapshot));
        snapshot.revision = 11;
        snapshot.frame.revision = 5;
        assert_eq!(
            model.install_predict_snapshot(snapshot).unwrap(),
            super::super::reduction::Observation::Stale
        );
        assert_eq!(
            model
                .frame_observation_for(PresentationSourceKind::Predict)
                .unwrap()
                .snapshotrevision,
            4
        );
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
            explore.frame = frame.clone();
        }
        model.connection = ConnectionState::Connected;
        model.record_presentation_sent(frame.clone());
        assert!(model.presentation_refresh().is_none());
        assert_eq!(model.presentation_recovery_refresh(), Some(frame));
    }

    #[test]
    fn selected_product_refresh_coalesces_pending_frames() {
        let mut model = bootstrapped();
        model.set_foreground_feature(FeatureId::Explore);
        let mut explore = model.explore.snapshot.clone().unwrap();
        explore.revision += 1;
        explore.ready = true;
        explore.frame = visual_frame(PresentationSourceKind::Explore, 1);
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
        explore.frame.revision = 2;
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
        admitted.selected = first.source;
        assert_eq!(
            model.reduce_reply(
                selection,
                Ok(ApplicationReply::PresentationSelect(admitted)),
            ),
            None
        );
        assert_eq!(
            model.explore.snapshot.as_ref().unwrap().frame,
            explore.frame
        );
    }

    #[test]
    fn explore_filter_detail_selection_navigation_and_viewport_refresh_foreground() {
        let mut model = bootstrapped();
        model.set_foreground_feature(FeatureId::Explore);
        let mut explore = model.explore.snapshot.clone().unwrap();
        explore.ready = true;
        explore.frame = visual_frame(PresentationSourceKind::Explore, 0);
        for revision in 1..=5 {
            explore.revision += 1;
            explore.frame.revision = revision;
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
                model.explore.snapshot.as_ref().unwrap().frame.revision,
                revision
            );
            if let Some(frame) = refresh {
                model.record_presentation_sent(frame);
            }
        }
    }

    #[test]
    fn annotation_edits_and_live_frames_refresh_selected_sources_without_duplicates() {
        let mut model = bootstrapped();
        model.set_foreground_feature(FeatureId::Annotate);
        let mut annotation = model.annotation.snapshot.clone().unwrap();
        annotation.ready = true;
        annotation.frame = visual_frame(PresentationSourceKind::Annotation, 0);
        for revision in 1..=3 {
            annotation.revision += 1;
            annotation.ui.documentrevision += 1;
            annotation.frame.revision = revision;
            let refresh = model.reduce_event(ApplicationEvent::AnnotationAnnotationChanged(
                crate::generated::AnnotationChanged {
                    snapshot: annotation.clone(),
                },
            ));
            assert_eq!(refresh.is_some(), revision == 1);
            assert_eq!(
                model.annotation.snapshot.as_ref().unwrap().frame.revision,
                revision
            );
            if let Some(frame) = refresh {
                model.record_presentation_sent(frame);
            }
        }
        assert!(
            model
                .reduce_event(ApplicationEvent::AnnotationAnnotationChanged(
                    crate::generated::AnnotationChanged {
                        snapshot: annotation,
                    },
                ))
                .is_none()
        );

        for frame_first in [true, false] {
            let mut full = model.annotation.snapshot.clone().unwrap();
            full.revision += 1;
            full.uirevision = full.revision;
            full.ui.documentrevision += 1;
            let mut pixels = full.frame.clone();
            pixels.revision += 1;
            let small = crate::generated::AnnotationFrameChanged {
                snapshot: crate::generated::AnnotationFrameState {
                    revision: full.revision + 1,
                    uirevision: full.uirevision,
                    frame: pixels.clone(),
                },
            };
            if frame_first {
                assert!(
                    model
                        .reduce_event(ApplicationEvent::AnnotationAnnotationFrameChanged(
                            small.clone()
                        ))
                        .is_none()
                );
            }
            let observed = model.reduce_event(ApplicationEvent::AnnotationAnnotationChanged(
                crate::generated::AnnotationChanged {
                    snapshot: full.clone(),
                },
            ));
            assert!(observed.is_none());
            if !frame_first {
                assert!(
                    model
                        .reduce_event(ApplicationEvent::AnnotationAnnotationFrameChanged(
                            small.clone()
                        ))
                        .is_none()
                );
            }
            model.record_presentation_sent(pixels.clone());
            assert_eq!(model.annotation.snapshot.as_ref().unwrap().frame, pixels);
            assert!(
                model
                    .reduce_event(ApplicationEvent::AnnotationAnnotationFrameChanged(small))
                    .is_none()
            );
            assert!(
                model
                    .reduce_event(ApplicationEvent::AnnotationAnnotationChanged(
                        crate::generated::AnnotationChanged { snapshot: full },
                    ))
                    .is_none()
            );
        }

        let installed = model.annotation.snapshot.clone().unwrap();
        let mut malformed = installed.clone();
        malformed.uirevision = malformed.revision + 1;
        assert!(model.annotation.install_snapshot(malformed).is_err());
        assert_eq!(model.annotation.snapshot.as_ref(), Some(&installed));
        for (index, ui_revision) in [installed.uirevision - 1, installed.uirevision + 1]
            .into_iter()
            .enumerate()
        {
            model.notices.dismiss_all();
            model.reduce_event(ApplicationEvent::AnnotationAnnotationFrameChanged(
                crate::generated::AnnotationFrameChanged {
                    snapshot: crate::generated::AnnotationFrameState {
                        revision: installed.revision,
                        uirevision: ui_revision,
                        frame: installed.frame.clone(),
                    },
                },
            ));
            // Dismissal acknowledges this protocol episode until a successful
            // bootstrap clears it, even when another malformed frame arrives.
            assert_eq!(model.notices.is_empty(), index != 0);
            assert_eq!(model.annotation.snapshot.as_ref(), Some(&installed));
        }
        model.notices.dismiss_all();
        let future = crate::generated::AnnotationFrameState {
            revision: installed.revision + 3,
            uirevision: installed.revision + 2,
            frame: visual_frame(
                PresentationSourceKind::Annotation,
                installed.frame.revision + 1,
            ),
        };
        model.reduce_event(ApplicationEvent::AnnotationAnnotationFrameChanged(
            crate::generated::AnnotationFrameChanged {
                snapshot: future.clone(),
            },
        ));
        let mut intermediate = installed.clone();
        intermediate.revision += 1;
        intermediate.uirevision = intermediate.revision;
        assert!(
            model
                .annotation
                .install_snapshot(intermediate.clone())
                .is_ok()
        );
        let mut malformed = intermediate.clone();
        malformed.uirevision = future.uirevision;
        assert!(model.annotation.install_snapshot(malformed).is_err());
        let mut matching = intermediate.clone();
        matching.revision = future.uirevision;
        matching.uirevision = future.uirevision;
        assert!(model.annotation.install_snapshot(matching).is_ok());
        assert_eq!(
            model.annotation.snapshot.as_ref().unwrap().frame,
            future.frame
        );
        assert_eq!(
            model.annotation.snapshot.as_ref().unwrap().revision,
            future.revision
        );
        assert!(model.annotation.install_snapshot(intermediate).is_ok());
        assert_eq!(
            model.annotation.snapshot.as_ref().unwrap().revision,
            future.revision
        );
        assert!(model.notices.is_empty());

        model.set_foreground_feature(FeatureId::Live);
        let mut live = model.live_snapshot.clone().unwrap();
        live.running = true;
        live.frame = visual_frame(PresentationSourceKind::Live, 0);
        for revision in 1..=2 {
            live.revision += 1;
            live.completedframes += 1;
            live.frame.revision = revision;
            let refresh =
                model.reduce_event(ApplicationEvent::LiveLiveFrameCompleted((&live).into()));
            assert_eq!(refresh.is_some(), revision == 1);
            assert_eq!(
                model.live_snapshot.as_ref().unwrap().frame.revision,
                revision
            );
            if let Some(frame) = refresh {
                model.record_presentation_sent(frame);
            }
        }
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
        predict.frame = visual_frame(PresentationSourceKind::Predict, 1);
        assert_eq!(
            model.reduce_event(ApplicationEvent::PredictPredictChanged(
                crate::generated::PredictChanged {
                    snapshot: predict.clone(),
                },
            )),
            Some(predict.frame.clone())
        );
        assert!(model.source_for(PresentationSourceKind::Predict).is_some());

        for (page, kind) in [
            (FeatureId::Predict, PresentationSourceKind::Predict),
            (FeatureId::Live, PresentationSourceKind::Live),
        ] {
            let source = visual_frame(kind, 1);
            let mut camera_read = None;
            let document = match kind {
                PresentationSourceKind::Predict => {
                    let snapshot = model.predict_snapshot.as_mut().unwrap();
                    snapshot.frame = source.clone();
                    snapshot.document.clone()
                }
                PresentationSourceKind::Live => {
                    let snapshot = model.live_snapshot.as_mut().unwrap();
                    snapshot.frame = source.clone();
                    snapshot.capture.source = crate::generated::LiveSource::VideoDevice;
                    snapshot.capture.mode = crate::generated::LiveCaptureMode::Processing;
                    snapshot.capture.sourceextent = source.extent.clone();
                    snapshot.capture.committed = source.content.clone();
                    let image = live_image(snapshot, source.revision, false);
                    let document = snapshot.document.clone();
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
            upscale.input = source;
            upscale.revision += 1;
            upscale.ready = true;
            upscale.frame = visual_frame(PresentationSourceKind::Upscale, upscale.revision);
            upscale.methods[0].available = true;
            upscale.methods[0].completed = model.requested_upscale.clone();
            upscale.methods[0].frame = upscale.frame.clone();
            assert_eq!(
                model.reduce_event(ApplicationEvent::UpscaleUpscaleChanged(
                    crate::generated::UpscaleChanged {
                        snapshot: upscale.clone(),
                    },
                )),
                Some(upscale.frame.clone())
            );
            assert_eq!(model.current_upscale(), Some(&upscale));
            assert!(model.source_for(PresentationSourceKind::Upscale).is_some());
            if kind == PresentationSourceKind::Live {
                model.record_presentation_sent(upscale.frame.clone());
                drop(camera_read);
                model.set_drawable_live(None);
                assert!(model.viewer_upscale_request(upscale.kernel).is_none());
                assert!(model.viewer_annotation_request(page).is_none());
                assert_eq!(model.current_upscale(), Some(&upscale));
                assert!(model.presentation_refresh().is_none());
                model.live_snapshot.as_mut().unwrap().frame.revision += 1;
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
        upscale.input = source.clone();
        upscale.frame = visual_frame(PresentationSourceKind::Upscale, 1);
        upscale.kernel = crate::generated::UpscaleKernel::Default;
        model.upscale_snapshot = Some(upscale.clone());
        assert!(model.current_upscale().is_none());
        upscale.kernel = crate::generated::UpscaleKernel::RealPlksr;
        upscale.methods[2].available = true;
        upscale.methods[2].completed = model.requested_upscale.clone();
        upscale.methods[2].frame = upscale.frame.clone();
        model.upscale_snapshot = Some(upscale.clone());
        assert!(model.current_upscale().is_some());
        model.explore.requested_selection = Some(4);
        assert!(model.current_upscale().is_none());
        model.explore.requested_selection = None;
        model.explore.snapshot.as_mut().unwrap().frame.cleanrevision += 1;
        assert!(model.current_upscale().is_none());
        model.explore.snapshot.as_mut().unwrap().frame = source;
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
        let document = bootstrapped().explore.snapshot.unwrap().document;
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
        succeeded.frame = visual_frame(PresentationSourceKind::Predict, 1);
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
        assert!(model.source_for(PresentationSourceKind::Predict).is_some());
        let mut newer = running.clone();
        newer.revision += 2;
        newer.operation.generationfrontier = 3;
        newer.operation.active = false;
        newer.operation.terminal.generation = 3;
        newer.operation.terminal.outcome = ComputeOperationOutcome::Succeeded;
        newer.frame = visual_frame(PresentationSourceKind::Predict, 2);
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
        baseline.contentidentity = 1_u64 << 40;
        baseline.frame = visual_frame(PresentationSourceKind::Predict, 4);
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
        baseline.labels = vec![label; 4096];
        model.install_predict_snapshot(baseline.clone()).unwrap();
        let pointer = model.predict_snapshot.as_ref().unwrap().labels.as_ptr();
        let mut progress = PredictProgressState::from(&baseline);
        progress.revision = 13;
        progress.operation.progress.sequence = 3;
        progress.operation.progress.completed = 3;
        model.reduce_event(ApplicationEvent::PredictPredictProgress(PredictProgress {
            snapshot: progress.clone(),
        }));
        assert!(model.notices.is_empty());
        assert_eq!(
            model.predict_snapshot.as_ref().unwrap().labels.as_ptr(),
            pointer
        );
        model.reduce_event(ApplicationEvent::PredictPredictProgress(PredictProgress {
            snapshot: progress.clone(),
        }));
        assert!(model.notices.is_empty());
        assert_eq!(
            model.predict_snapshot.as_ref().unwrap().labels.as_ptr(),
            pointer
        );
        let mut image = baseline.clone();
        image.revision = 12;
        image.operation.progress.sequence = 2;
        image.operation.progress.completed = 2;
        image.frame = visual_frame(PresentationSourceKind::Predict, 5);
        image.contentidentity += 1;
        model.install_predict_snapshot(image.clone()).unwrap();
        let installed = model.predict_snapshot.as_ref().unwrap();
        assert_eq!(installed.revision, 13);
        assert_eq!(installed.operation.progress.completed, 3);
        assert_eq!(installed.frame, image.frame);
        assert_eq!(installed.contentidentity, image.contentidentity);
        model.install_predict_snapshot(baseline).unwrap(); // delayed Start reply
        assert_eq!(model.predict_snapshot.as_ref().unwrap().frame, image.frame);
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
        assert_eq!(model.predict_snapshot.as_ref().unwrap().frame, image.frame);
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
    fn install_presentation_snapshot(
        &mut self,
        value: PresentationState,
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
                || None,
            );
        }
        Ok(observation)
    }
}
