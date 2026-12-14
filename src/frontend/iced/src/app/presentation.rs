use super::*;
use crate::generated::PresentationSourceKind;

#[derive(Debug, Clone)]
pub enum Message {
    Surface(crate::presentation_surface::Notification),
    Redraw(Surface),
}

#[derive(Default)]
pub(super) struct Controller {
    surface: Option<Surface>,
    // Last completion-associated allocation. An advertised growth allocation
    // is not evidence that the incumbent's delayed receipt is obsolete.
    incumbent: Option<Surface>,
    withdrawn: [Option<crate::presentation_surface::Withdrawal>;
        crate::generated::PRESENTATION_SOURCE_KIND_VALUES.len()],
    pending: Option<Surface>,
    pending_rejected: bool,
    retained: Option<Surface>,
    gallery: Option<GalleryRestoration>,
    selection: Option<(u64, GalleryIdentity)>,
    gallery_blocked: Option<GalleryHandoff>,
    // Monotonic physical receipt frontier; a deferred loss survives its request
    // acknowledgement without letting duplicate callbacks restart recovery.
    gallery_rejection_revision: u64,
    gallery_loss: Option<GalleryHandoff>,
    viewer: Option<(u64, u32)>,
    suspended: Option<SuspendedViewer>,
    pub(super) stop_requested: bool,
}

#[derive(Clone, PartialEq)]
struct GalleryIdentity {
    dataset: u64,
    frame: VisualFrame,
}

impl GalleryIdentity {
    // Detail and a pending viewer transition retain the same Explore context.
    // They suspend Gallery demand without abandoning a returning atlas receipt.
    fn context() -> Option<Self> {
        let (dataset, _, frame) = crate::presentation_surface::metadata::explore_selection()?;
        Some(Self { dataset, frame })
    }

    fn current(model: &ApplicationModel) -> Option<Self> {
        let (dataset, mode, frame) = crate::presentation_surface::metadata::explore_selection()?;
        (model.foreground_visual() == Some(PresentationSourceKind::Explore)
            && model.explore.requested_selection.is_none()
            && model.explore.desired_selection.is_none()
            && mode == crate::generated::ExploreMode::Gallery)
            .then_some(Self { dataset, frame })
    }

    fn same_context(&self, other: &Self) -> bool {
        self.dataset == other.dataset && self.frame.source == other.frame.source
    }

    fn contains(&self, content: &crate::presentation_surface::GalleryContent) -> bool {
        content.metadata.dataset.identity == self.dataset
            && content.metadata.frame.source == self.frame.source
    }

    fn matches(&self, content: &crate::presentation_surface::GalleryContent) -> bool {
        self.contains(content) && content.metadata.frame == self.frame
    }
}

// Paired Gallery metadata supplies context independently of logical snapshots;
// malformed receipts use retained Explore context. The physical receipt supplies
// exact product identity and ordering, including retained older products.
struct GalleryHandoff {
    context: GalleryIdentity,
    frame: FrameReady,
}

impl GalleryHandoff {
    fn matches(&self, identity: &GalleryIdentity) -> bool {
        self.context.same_context(identity) && self.frame.matches_content(&identity.frame)
    }
}

#[derive(Clone, Copy, PartialEq)]
enum GalleryStatus {
    Needed,
    Waiting,
    Drawable,
    Failed,
}

struct GalleryRestoration {
    identity: GalleryIdentity,
    status: GalleryStatus,
}

struct SuspendedViewer {
    route: FeatureId,
    request: Option<crate::generated::UpscaleRequest>,
}

enum ViewerOutcome {
    Opened(crate::generated::UpscaleRequest),
    Replaced(crate::generated::UpscaleRequest),
    Abandoned,
}

struct Update {
    native: Option<(FrameReady, Option<Surface>)>,
    redraw: bool,
}

fn queued_redraw(surface: Surface) -> Task<Message> {
    crate::presentation_surface::trace_surface("redraw_queued", surface);
    let mut first_poll = true;
    Task::perform(
        std::future::poll_fn(move |context| {
            if std::mem::take(&mut first_poll) {
                context.waker().wake_by_ref();
                std::task::Poll::Pending
            } else {
                std::task::Poll::Ready(())
            }
        }),
        move |()| Message::Redraw(surface),
    )
}

impl Controller {
    pub(super) fn suspend_viewer(&mut self, model: &ApplicationModel, route: FeatureId) {
        self.stop_requested |= model.has_pending(ApplicationIntentEndpoint::UpscaleStop);
        if self.suspended.is_none() {
            self.suspended = Some(SuspendedViewer {
                route,
                request: model.requested_upscale.clone(),
            });
        }
    }

    fn abandon_viewer(&mut self) -> Option<ViewerOutcome> {
        self.suspended = None;
        self.viewer.take().map(|_| ViewerOutcome::Abandoned)
    }

    fn reconcile_viewer(
        &mut self,
        model: &ApplicationModel,
        route: FeatureId,
    ) -> Option<ViewerOutcome> {
        if model.connection != crate::view_model::ConnectionState::Connected {
            return None;
        }
        let selected = match route {
            FeatureId::Validate => {
                let state = model.workflow.validation.as_ref()?;
                if !state.detail
                    || model.has_pending(ApplicationIntentEndpoint::ValidationCloseDetail)
                {
                    return self.abandon_viewer();
                }
                if model.has_pending(ApplicationIntentEndpoint::ValidationSelectSample) {
                    return None;
                }
                let selection = state.selected.as_ref()?;
                (state.contentidentity, selection.datasetindex)
            }
            FeatureId::Explore => {
                let state = model.explore.snapshot.as_ref()?;
                if state.mode != crate::generated::ExploreMode::Detail
                    || model.explore_stopping()
                    || model.explore.desired_close
                    || model.has_pending(ApplicationIntentEndpoint::ExploreCloseDetail)
                {
                    return self.abandon_viewer();
                }
                let selection = state.selectedimage?;
                if !state.ready
                    || state.busy
                    || state.renderpending
                    || model.explore.navigation_offset != 0
                    || model.has_pending(ApplicationIntentEndpoint::ExploreNavigate)
                    || model
                        .explore
                        .requested_selection
                        .is_some_and(|id| id != selection)
                {
                    return None;
                }
                (state.dataset.identity, selection)
            }
            _ => return self.abandon_viewer(),
        };
        let (frame, document) = model.viewer_base_source()?;
        let same = self.viewer == Some(selected);
        let suspended = self.suspended.take();
        let resuming = suspended.is_some();
        if let Some(suspended) = suspended
            && suspended.route == route
            && same
            && let Some(request) = suspended.request
            && request.source == frame
            && request.document == document
        {
            return Some(ViewerOutcome::Opened(request));
        }
        let existing = model.requested_upscale.as_ref();
        if !resuming
            && same
            && existing
                .is_none_or(|request| request.source == frame && request.document == document)
        {
            return None;
        }
        let request = crate::generated::UpscaleRequest {
            source: frame,
            document,
            kernel: existing
                .filter(|_| same && !resuming)
                .map_or(crate::generated::UpscaleKernel::Default, |request| {
                    request.kernel
                }),
        };
        let previous = self.viewer.replace(selected);
        Some(if (!same || resuming) && previous.is_some() {
            ViewerOutcome::Replaced(request)
        } else {
            ViewerOutcome::Opened(request)
        })
    }

    pub(super) fn surface(&self) -> Option<Surface> {
        if let Some(pending) = self.pending {
            return Some(pending);
        }
        self.surface.map(|mut surface| {
            surface.frame = self
                .retained
                .filter(|retained| crate::presentation_surface::same_allocation(*retained, surface))
                .and_then(|retained| retained.frame);
            surface
        })
    }

    fn update(
        &mut self,
        message: Message,
        model: &ApplicationModel,
        destination: FeatureId,
    ) -> Update {
        let mut update = Update {
            native: None,
            redraw: false,
        };
        match message {
            Message::Surface(crate::presentation_surface::Notification::BindingChanged) => {
                self.retire_frame();
                self.surface = None;
                self.incumbent = None;
                self.withdrawn.fill(None);
                self.gallery_rejection_revision = 0;
                update.redraw = true;
            }
            Message::Surface(crate::presentation_surface::Notification::Native(frame)) => {
                update.native = Some((frame, self.surface()));
                update.redraw = self.present(frame, model, destination);
            }
            Message::Surface(crate::presentation_surface::Notification::ArenaRetiring(arena)) => {
                if self
                    .pending
                    .and_then(|surface| surface.frame)
                    .is_some_and(|frame| {
                        (frame.high, frame.low) == arena
                            && !crate::presentation_surface::has_live_read(frame)
                    })
                {
                    self.retire_pending();
                }
                crate::presentation_surface::retire_destination(arena);
                update.redraw = true;
            }
            Message::Surface(crate::presentation_surface::Notification::Withdrawn(withdrawal)) => {
                if let Some(index) = crate::generated::PRESENTATION_SOURCE_KIND_VALUES
                    .iter()
                    .position(|kind| {
                        crate::generated::presentation_source_session(*kind) == withdrawal.source
                    })
                    && self.withdrawn[index].is_none_or(|prior| prior.through <= withdrawal.through)
                {
                    self.withdrawn[index] = Some(withdrawal);
                }
                let withdrawn =
                    |surface: Surface| surface.frame.is_some_and(|frame| withdrawal.matches(frame));
                if self.retained.is_some_and(withdrawn) {
                    self.retained = None;
                }
                if self.pending.is_some_and(withdrawn) {
                    self.retire_pending();
                }
                if self.pending.is_none() && self.retained.is_none() {
                    self.surface = None;
                }
                crate::presentation_surface::withdraw_samples(withdrawal);
                update.redraw = true;
            }
            Message::Surface(crate::presentation_surface::Notification::Copied(frame)) => {
                crate::presentation_surface::complete_sample(frame);
                if self.pending.and_then(|surface| surface.frame) == Some(frame) {
                    self.pending_rejected = false;
                }
                update.redraw = true;
            }
            Message::Surface(crate::presentation_surface::Notification::SampleRejected(frame)) => {
                if !self.pending_rejected
                    && self.pending.and_then(|surface| surface.frame) == Some(frame)
                {
                    crate::presentation_surface::trace_surface(
                        "sample_rejection_received",
                        self.pending.expect("matching rejected publication"),
                    );
                    self.pending_rejected = true;
                    update.redraw = true;
                }
                self.reject_gallery_handoff(frame);
            }
            Message::Surface(crate::presentation_surface::Notification::Drawn) => {
                update.redraw = true;
            }
            Message::Redraw(surface) => {
                if self.surface.is_some_and(|current| {
                    crate::presentation_surface::same_allocation(current, surface)
                }) {
                    crate::presentation_surface::trace_surface("redraw_requested", surface);
                    update.redraw = true;
                }
            }
        }
        update
    }

    fn trace_redraw_decision(&self, previous: Option<Surface>, outcome: &str) {
        #[cfg(target_arch = "wasm32")]
        if crate::presentation_surface::surface_trace_enabled() {
            // Surface contains only numeric identities, geometry and flags.
            // Project those fields only when the existing surface trace is enabled.
            let identity = |surface: Option<Surface>| {
                surface.map_or_else(
                    || "null".to_owned(),
                    |surface| {
                        let crop = surface.crop.map_or_else(
                            || "null".to_owned(),
                            |crop| format!("{crop:?}"),
                        );
                        let viewer = surface.viewer_identity.map_or_else(
                            || "null".to_owned(),
                            |(dataset, image)| format!("[{dataset},{image}]"),
                        );
                        format!(
                            "{{{},\"crop\":{crop},\"viewer_identity\":{viewer},\"fit_revision\":{}}}",
                            crate::presentation_surface::surface_trace_fields(surface, surface),
                            surface.fit_revision,
                        )
                    })
            };
            let current = self.surface();
            let gallery_awaiting_display = current
                .and_then(|surface| surface.frame)
                .is_some_and(crate::presentation_surface::gallery::awaiting_display);
            crate::presentation_surface::emit_surface_trace(&format!(
                "{{\"event\":\"iced.presentation.redraw_decision\",\"outcome\":\"{outcome}\",\"changed\":{},\"gallery_awaiting_display\":{gallery_awaiting_display},\"pending_rejected\":{},\"previous\":{},\"current\":{},\"pending\":{},\"retained\":{},\"renderer_retained\":{}}}",
                current != previous,
                self.pending_rejected,
                identity(previous),
                identity(current),
                identity(self.pending),
                identity(self.retained),
                identity(crate::presentation_surface::retained_surface()),
            ));
        }
        #[cfg(not(target_arch = "wasm32"))]
        let _ = (previous, outcome);
    }

    pub(super) fn redraw(&self, previous: Option<Surface>) -> Task<Message> {
        match self.surface() {
            Some(surface) if self.surface() != previous && surface.frame.is_none() => {
                self.trace_redraw_decision(previous, "queued");
                queued_redraw(surface)
            }
            _ if self.surface() != previous
                || self
                    .surface()
                    .and_then(|surface| surface.frame)
                    .is_some_and(crate::presentation_surface::gallery::awaiting_display) =>
            {
                self.trace_redraw_decision(previous, "requested");
                iced::window::request_redraw()
            }
            _ => {
                self.trace_redraw_decision(previous, "none");
                Task::none()
            }
        }
    }
}

impl Drop for Controller {
    fn drop(&mut self) {
        self.retire_frame();
    }
}

impl App {
    pub(super) fn abandon_viewer(&mut self) {
        let outcome = self.presentation.abandon_viewer().or_else(|| {
            self.model
                .requested_upscale
                .is_some()
                .then_some(ViewerOutcome::Abandoned)
        });
        self.finish_viewer_departure(outcome.is_some());
    }

    fn finish_viewer_departure(&mut self, stop: bool) {
        self.model.abandon_viewer();
        self.model.set_foreground_feature(self.workspace.active());
        self.presentation.stop_requested |= stop;
        self.dispatch_viewer_desired();
    }

    pub(super) fn rebase_page(&mut self, feature: FeatureId) {
        let prior = self
            .presentation
            .suspended
            .as_ref()
            .map_or(self.workspace.active(), |suspended| suspended.route);
        if prior != feature {
            if prior == FeatureId::Live {
                self.leave_live_workspace();
            }
            self.abandon_viewer();
            self.presentation.retire_frame();
        }
        self.model.set_foreground_feature(feature);
        self.workspace.rebase(feature, &mut self.model);
        if prior != feature {
            self.refresh_live_devices();
        }
    }

    pub(super) fn reconcile_viewer(&mut self) {
        let outcome = self
            .presentation
            .reconcile_viewer(&self.model, self.workspace.active());
        self.on_viewer(outcome);
    }

    fn on_viewer(&mut self, mut outcome: Option<ViewerOutcome>) {
        // A method can be selected while this viewer's initial render is
        // pending. Keep that exact request when applying the automatic open.
        if let Some(ViewerOutcome::Opened(request) | ViewerOutcome::Replaced(request)) =
            &mut outcome
            && let Some(selected) = self.model.requested_upscale.as_ref()
            && selected.source == request.source
            && selected.document == request.document
        {
            request.kernel = selected.kernel;
        }
        match outcome {
            Some(ViewerOutcome::Opened(request)) => self.model.request_upscale(request),
            Some(ViewerOutcome::Replaced(request)) => {
                self.finish_viewer_departure(true);
                self.model.request_upscale(request);
            }
            Some(ViewerOutcome::Abandoned) => {
                self.finish_viewer_departure(true);
            }
            None => {}
        }
    }
    pub(super) fn on_presentation(&mut self, message: Message) -> Task<crate::message::Message> {
        let drawn = matches!(
            &message,
            Message::Surface(crate::presentation_surface::Notification::Drawn)
        );
        if matches!(
            message,
            Message::Surface(crate::presentation_surface::Notification::BindingChanged)
        ) {
            self.model.clear_graphics_selection();
        }
        if let Message::Surface(crate::presentation_surface::Notification::Withdrawn(withdrawal)) =
            message
        {
            self.model.withdraw_explore_action(withdrawal);
        }
        let update = self
            .presentation
            .update(message, &self.model, self.workspace.active());
        if drawn {
            self.drain_live_preview();
        }
        if let Some((frame, surface)) = update.native {
            if update.redraw {
                self.model.observe_explore_action(frame);
            }
            if let Some(integration) = self.integration.as_mut() {
                integration.observe_reporting(|reporting| {
                    reporting.observe_native_frame(frame, surface);
                });
            }
        }
        self.reconcile_surface_frame();
        if drawn {
            self.reconcile_viewer();
            self.dispatch_viewer_desired();
        }
        if let Some(frame) = self.model.presentation_refresh() {
            self.select_presentation(frame);
        }
        if update.redraw {
            iced::window::request_redraw()
        } else {
            Task::none()
        }
    }

    pub(super) fn on_window(
        &mut self,
        event: iced::window::Event,
    ) -> Task<crate::message::Message> {
        match event {
            iced::window::Event::Opened {
                size, scale_factor, ..
            } => {
                self.model.window_width = size.width as u32;
                self.model.window_height = size.height as u32;
                self.model.scale_factor = f64::from(scale_factor);
            }
            iced::window::Event::Resized(size) => {
                #[cfg(target_arch = "wasm32")]
                if crate::presentation_surface::surface_trace_enabled() {
                    crate::presentation_surface::emit_surface_trace(&format!(
                        "{{\"event\":\"iced.window.model_resize\",\"width\":{},\"height\":{}}}",
                        size.width, size.height
                    ));
                }
                self.model.window_width = size.width as u32;
                self.model.window_height = size.height as u32;
            }
            iced::window::Event::Rescaled(scale_factor) => {
                self.model.scale_factor = f64::from(scale_factor);
            }
            _ => return Task::none(),
        }
        self.dispatch_explore_viewport()
    }

    pub(super) fn transition_page(&mut self, feature: FeatureId) -> Task<crate::message::Message> {
        if self.workspace.active() == feature {
            return Task::none();
        }
        self.interaction_revision = self.interaction_revision.saturating_add(1);
        self.status.close();
        self.status.focus = None;
        if self.workspace.active() == FeatureId::Live {
            self.leave_live_workspace();
        }
        self.abandon_viewer();
        self.presentation.retire_frame();
        self.workspace.select(feature);
        self.model.set_foreground_feature(feature);
        self.workspace.sync_workflows(&mut self.model);
        self.refresh_live_devices();
        self.reconcile_surface_frame();
        if let Some(frame) = self.model.presentation_refresh() {
            self.select_presentation(frame);
        }
        let task = if self.settings.draft().is_some() && self.model.settings_edit_available() {
            match self
                .settings
                .state_mut()
                .edit(EditCadence::Immediate, |draft| {
                    crate::generated::edit_currentview(draft, feature)
                }) {
                Ok(schedule) => self.handle_settings_schedule(schedule),
                Err(detail) => {
                    self.model.report_admission_error(
                        ApplicationIntentEndpoint::SettingsUpdate,
                        UiError::invalid(detail),
                    );
                    Task::none()
                }
            }
        } else {
            Task::none()
        };
        self.reconcile_viewer();
        self.dispatch_viewer_desired();
        task
    }

    pub(super) fn select_presentation(
        &mut self,
        source: crate::generated::PresentationSourceIdentity,
    ) {
        if self
            .model
            .has_pending(ApplicationIntentEndpoint::PresentationSelect)
        {
            return;
        }
        let gallery = GalleryIdentity::current(&self.model)
            .filter(|identity| identity.frame.source == source);
        if gallery.as_ref().is_some_and(|identity| {
            self.presentation.gallery.as_ref().is_some_and(|demand| {
                demand.identity == *identity && demand.status == GalleryStatus::Failed
            })
        }) {
            return;
        }
        if gallery.is_some() && self.presentation.gallery_admission_blocked() {
            return;
        }
        let mut request = 0;
        let submitted = self.submit_intent(
            ApplicationIntentEndpoint::PresentationSelect,
            |correlation| {
                request = correlation;
                crate::generated::encode_presentation_Select(correlation, source.clone())
            },
        );
        if submitted {
            self.presentation.selection = gallery.clone().map(|identity| (request, identity));
            self.model.record_presentation_sent(source);
            for evidence in [
                &mut self.presentation.gallery_loss,
                &mut self.presentation.gallery_blocked,
            ] {
                if gallery.as_ref().is_some_and(|identity| {
                    evidence
                        .as_ref()
                        .is_some_and(|handoff| handoff.matches(identity))
                }) {
                    *evidence = None;
                }
            }
        }
        if let Some(identity) = gallery
            && let Some(demand) = self.presentation.gallery.as_mut()
            && demand.identity == identity
            && demand.status != GalleryStatus::Drawable
        {
            demand.status = if submitted {
                GalleryStatus::Waiting
            } else {
                GalleryStatus::Failed
            };
        }
        self.model
            .set_gallery_presentation(self.presentation.gallery_presentation());
    }

    pub(super) fn settle_presentation_select(&mut self, correlation: u64, succeeded: bool) {
        if self
            .presentation
            .selection
            .as_ref()
            .is_some_and(|(request, _)| *request == correlation)
            && let Some((_, identity)) = self.presentation.selection.take()
            && !succeeded
            && let Some(demand) = self.presentation.gallery.as_mut()
            && demand.identity.dataset == identity.dataset
            && demand.identity.frame.source == identity.frame.source
            && demand.status != GalleryStatus::Drawable
        {
            demand.status = GalleryStatus::Failed;
        }
    }

    pub(super) fn reconcile_surface_frame(&mut self) {
        if let Err(error) = self
            .presentation
            .reconcile(&self.model, self.workspace.active(), false)
        {
            self.retire_peer(error);
            return;
        }
        if self
            .presentation
            .gallery
            .as_ref()
            .is_some_and(|demand| demand.status == GalleryStatus::Needed)
            && self.presentation.pending.is_none()
            && !self.presentation.gallery_admission_blocked()
        {
            self.model.invalidate_presentation_selection();
        }
        self.model.set_drawable_live(
            self.presentation
                .surface()
                .filter(|_| self.workspace.active() == FeatureId::Live),
        );
        if self.workspace.active() == FeatureId::Live && self.model.live_picker_workspace() {
            if self
                .workspace
                .live_editor()
                .finish_spatial_input(&self.model)
                .is_some()
            {
                self.drain_live_policy();
            }
            if self.model.requested_upscale.is_some()
                || self.model.foreground_visual() != Some(PresentationSourceKind::Live)
            {
                self.abandon_viewer();
            }
        }
        self.model
            .set_gallery_presentation(self.presentation.gallery_presentation());
    }

    pub(super) fn reconcile_presentation(&mut self, recovery: bool) {
        self.reconcile_viewer();
        if recovery {
            self.presentation.retry_gallery();
        }
        self.reconcile_surface_frame();
        self.dispatch_viewer_desired();
        if recovery
            && let Err(error) =
                self.presentation
                    .reconcile(&self.model, self.workspace.active(), true)
        {
            self.retire_peer(error);
            return;
        }
        let refresh = if recovery {
            self.model.presentation_recovery_refresh()
        } else {
            self.model.presentation_refresh()
        };
        if let Some(frame) = refresh {
            self.select_presentation(frame);
        }
    }

    #[cfg(test)]
    pub(super) fn present_native_frame(&mut self, frame: FrameReady) {
        drop(self.on_presentation(Message::Surface(
            crate::presentation_surface::Notification::Native(frame),
        )));
    }
}

impl Controller {
    fn gallery_presentation(&self) -> crate::view_model::GalleryPresentation {
        use crate::view_model::GalleryPresentation;
        match self.gallery.as_ref().map(|demand| demand.status) {
            Some(GalleryStatus::Needed | GalleryStatus::Waiting) => GalleryPresentation::Restoring,
            Some(GalleryStatus::Failed) => GalleryPresentation::Unavailable,
            Some(GalleryStatus::Drawable) | None => GalleryPresentation::Inactive,
        }
    }

    fn retry_gallery(&mut self) {
        if let Some(demand) = self.gallery.as_mut() {
            demand.status = GalleryStatus::Needed;
        }
    }

    fn reconcile_gallery(&mut self, model: &ApplicationModel, feature: FeatureId) {
        let context = GalleryIdentity::context();
        // Reconnect temporarily removes snapshots. The settled route and next
        // authoritative context determine abandonment, not that transient gap.
        for evidence in [&mut self.gallery_loss, &mut self.gallery_blocked] {
            if feature != FeatureId::Explore
                || context.as_ref().is_some_and(|context| {
                    evidence
                        .as_ref()
                        .is_some_and(|handoff| !handoff.context.same_context(context))
                })
            {
                *evidence = None;
            }
        }
        if feature == FeatureId::Explore && context.is_none() {
            return;
        }
        let identity = (feature == FeatureId::Explore)
            .then(|| GalleryIdentity::current(model))
            .flatten();
        let Some(identity) = identity else {
            self.gallery = None;
            self.selection = None;
            return;
        };
        if self
            .gallery
            .as_ref()
            .is_none_or(|demand| demand.identity != identity)
        {
            // Advancing the same gallery is native notification-driven. A new
            // dataset or return from Detail needs its own publication request.
            let status = self
                .gallery
                .as_ref()
                .filter(|demand| {
                    demand.identity.same_context(&identity)
                        && demand.status != GalleryStatus::Failed
                })
                .map_or(GalleryStatus::Needed, |demand| {
                    if demand.status == GalleryStatus::Drawable {
                        GalleryStatus::Waiting
                    } else {
                        demand.status
                    }
                });
            self.gallery = Some(GalleryRestoration { identity, status });
        }
        self.observe_gallery_display();
    }

    // Query only on ordinary notifications. Keep the receipt after settlement
    // until its exact demand submits recovery, even if the snapshot arrives later.
    fn gallery_admission_blocked(&self) -> bool {
        self.gallery_blocked.as_ref().is_some_and(|handoff| {
            crate::presentation_surface::publication_admission_blocked(handoff.frame)
        }) || self.gallery_loss.as_ref().is_some_and(|handoff| {
            // Metadata-less rejection becomes an admission fact only after its
            // exact physical content matches the installed Gallery demand.
            self.gallery
                .as_ref()
                .is_some_and(|demand| handoff.matches(&demand.identity))
                && crate::presentation_surface::publication_admission_blocked(handoff.frame)
        })
    }

    fn supersede_gallery_handoffs(
        &mut self,
        frame: FrameReady,
        content: &crate::presentation_surface::GalleryContent,
    ) {
        for evidence in [&mut self.gallery_loss, &mut self.gallery_blocked] {
            if evidence.as_ref().is_some_and(|handoff| {
                handoff.context.contains(content)
                    && frame.presentation_revision >= handoff.frame.presentation_revision
            }) {
                *evidence = None;
            }
        }
    }

    fn observe_gallery_display(&mut self) {
        let displayed = crate::presentation_surface::gallery::displayed();
        if let Some((surface, content)) = displayed.as_ref()
            && let Some(frame) = surface.frame
        {
            self.supersede_gallery_handoffs(frame, content);
        }
        let Some(demand) = self.gallery.as_mut() else {
            return;
        };
        if let Some((surface, _)) = displayed
            .as_ref()
            .filter(|(_, content)| demand.identity.matches(content))
        {
            // An older drawable receipt cannot satisfy a later loss of the same
            // product, nor erase a blocked publication awaiting reader settlement.
            if ![&self.gallery_loss, &self.gallery_blocked]
                .into_iter()
                .any(|evidence| {
                    evidence
                        .as_ref()
                        .is_some_and(|handoff| handoff.matches(&demand.identity))
                })
            {
                demand.status = GalleryStatus::Drawable;
            }
            self.retained = Some(*surface);
            self.surface = Some(*surface);
        } else if demand.status == GalleryStatus::Drawable && displayed.is_none() {
            // A renderer loss is a new availability edge, not an acknowledgement.
            demand.status = GalleryStatus::Needed;
        }
    }

    fn reject_gallery_handoff(&mut self, frame: FrameReady) {
        let rejected_pending =
            self.pending_rejected && self.pending.and_then(|surface| surface.frame) == Some(frame);
        if frame.content_session
            != crate::generated::presentation_source_session(PresentationSourceKind::Explore)
            || (!rejected_pending && frame.presentation_revision <= self.gallery_rejection_revision)
        {
            return;
        }
        // Consume even irrelevant receipts. Exact pending-sample failure still
        // retires that sample after a newer malformed offer, but cannot replace
        // newer loss evidence or interrupt a useful newer gallery publication.
        self.gallery_rejection_revision = self
            .gallery_rejection_revision
            .max(frame.presentation_revision);
        let content = crate::presentation_surface::gallery::matching(Some(frame));
        let retained_context = GalleryIdentity::context()
            .or_else(|| self.gallery.as_ref().map(|demand| demand.identity.clone()));
        let context = match content.as_ref() {
            Some(content) => {
                // Valid paired Gallery metadata is authoritative even during a
                // reconnect snapshot gap. An installed context can disqualify
                // a foreign dataset/source without gating independent graphics.
                if retained_context
                    .as_ref()
                    .is_some_and(|context| !context.contains(content))
                {
                    return;
                }
                GalleryIdentity {
                    dataset: content.metadata.dataset.identity,
                    frame: content.metadata.frame.clone(),
                }
            }
            None => {
                // A valid non-Gallery product never becomes gallery loss. With
                // no metadata, only retained Explore context can qualify the
                // receipt for exact matching against a later Gallery demand.
                if crate::presentation_surface::metadata::surface(frame).is_some() {
                    return;
                }
                let Some(context) = retained_context else {
                    return;
                };
                context
            }
        };
        if self
            .pending
            .and_then(|surface| surface.frame)
            .is_some_and(|pending| {
                !rejected_pending && pending.presentation_revision >= frame.presentation_revision
            })
            || self
                .gallery_loss
                .as_ref()
                .is_some_and(|loss| loss.frame.presentation_revision >= frame.presentation_revision)
            || (!rejected_pending
                && self
                    .incumbent
                    .and_then(|surface| surface.frame)
                    .is_some_and(|previous| {
                        previous.presentation_revision >= frame.presentation_revision
                    }))
        {
            return;
        }
        if content.is_some()
            && self.gallery_blocked.as_ref().is_none_or(|blocked| {
                blocked.frame.presentation_revision < frame.presentation_revision
            })
            && crate::presentation_surface::publication_admission_blocked(frame)
        {
            self.gallery_blocked = Some(GalleryHandoff {
                context: context.clone(),
                frame,
            });
        }
        let loss = GalleryHandoff { context, frame };
        if let Some(demand) = self.gallery.as_mut()
            && loss.matches(&demand.identity)
            && demand.status != GalleryStatus::Failed
        {
            demand.status = GalleryStatus::Waiting;
        }
        self.gallery_loss = Some(loss);
    }

    fn present(
        &mut self,
        frame: FrameReady,
        model: &ApplicationModel,
        destination: FeatureId,
    ) -> bool {
        let Some(owner) = ApplicationModel::page_visual_source(destination) else {
            crate::presentation_surface::release(frame);
            return false;
        };
        if self.pending.and_then(|pending| pending.frame) == Some(frame) {
            return false;
        }
        let Some(surface) = crate::presentation_surface::metadata::surface(frame) else {
            self.reject_gallery_handoff(frame);
            crate::presentation_surface::release(frame);
            return false;
        };
        if self
            .withdrawn
            .iter()
            .flatten()
            .any(|withdrawal| withdrawal.matches(frame))
        {
            crate::presentation_surface::release(frame);
            return false;
        }
        if let Some(previous) = self.incumbent.and_then(|surface| surface.frame)
            && previous.presentation_revision >= frame.presentation_revision
        {
            if previous != frame {
                crate::presentation_surface::release(frame);
            }
            return false;
        }
        let derived = crate::presentation_surface::metadata::paired::<
            crate::generated::UpscaleImageMetadata,
        >(frame);
        let same_route = frame.content_session
            == crate::generated::presentation_source_session(owner)
            || derived
                .as_ref()
                .is_some_and(|image| image.input.source.kind == owner);
        if !same_route
            || derived.as_ref().is_some_and(|image| {
                !crate::presentation_surface::metadata::admits_derived(
                    frame,
                    image,
                    model.requested_upscale.as_ref(),
                )
            })
        {
            crate::presentation_surface::release(frame);
            return false;
        }
        if !crate::presentation_surface::accept_publication(frame) {
            self.reject_gallery_handoff(frame);
            crate::presentation_surface::release(frame);
            return false;
        }
        crate::presentation_surface::metadata::select(frame);
        if let Some(previous) = self.pending.and_then(|pending| pending.frame)
            && previous != frame
        {
            // Batched UI updates may replace a frame before its first draw.
            // Actual encoded readers own independent sample holds; otherwise
            // this returns an unused sample or deduplicates its settled release.
            crate::presentation_surface::retire_publication(previous);
            crate::presentation_surface::discard_sample(previous);
        }
        crate::presentation_surface::invalidate_drawn_slot(frame);
        self.surface = Some(Surface {
            frame: None,
            ..surface
        });
        self.pending = Some(Surface {
            frame: Some(frame),
            ..surface
        });
        self.pending_rejected = false;
        if let Some(content) = crate::presentation_surface::gallery::matching(Some(frame)) {
            self.supersede_gallery_handoffs(frame, &content);
            if let Some(demand) = self.gallery.as_mut()
                && demand.identity.matches(&content)
            {
                demand.status = GalleryStatus::Waiting;
            }
        }
        self.incumbent = Some(surface);
        true
    }

    pub(super) fn retire_frame(&mut self) {
        crate::presentation_surface::authorize_draw(None);
        self.gallery = None;
        self.selection = None;
        self.gallery_blocked = None;
        self.gallery_loss = None;
        // Keep the physical receipt frontier, like incumbent, across page changes:
        // a delayed rejection from the departed page cannot cancel re-entry.
        crate::presentation_surface::retire_samples();
        self.retire_pending();
        self.retained = None;
        crate::presentation_surface::clear_drawn_detail();
    }

    fn retire_pending(&mut self) {
        self.pending_rejected = false;
        if let Some(frame) = self.pending.take().and_then(|surface| surface.frame) {
            crate::presentation_surface::retire_publication(frame);
            crate::presentation_surface::discard_sample(frame);
        }
    }

    #[cfg(test)]
    pub(super) fn discard(&mut self) {
        self.retire_frame();
        self.surface = None;
        self.incumbent = None;
    }

    fn reconcile(
        &mut self,
        model: &ApplicationModel,
        feature: FeatureId,
        _recovery: bool,
    ) -> Result<(), UiError> {
        if matches!(feature, FeatureId::Train | FeatureId::Export) {
            self.retire_frame();
            return Ok(());
        }
        self.reconcile_gallery(model, feature);
        if self.pending_rejected {
            self.retire_pending();
        }
        if let Some(surface) = self.pending {
            crate::presentation_surface::reconcile_completed(surface, model);
            if let Some(retained) = crate::presentation_surface::retained_surface()
                .filter(|retained| retained.frame == surface.frame)
            {
                self.retained = Some(retained);
                self.incumbent = Some(retained);
                self.pending = None;
                self.pending_rejected = false;
            }
        } else if let Some(retained) = self.retained {
            crate::presentation_surface::reconcile_completed(retained, model);
        }

        if self.gallery.as_ref().is_some_and(|demand| {
            demand.status != GalleryStatus::Failed
                && [&self.gallery_loss, &self.gallery_blocked]
                    .into_iter()
                    .any(|evidence| {
                        evidence
                            .as_ref()
                            .is_some_and(|handoff| handoff.matches(&demand.identity))
                    })
        }) && !model.has_pending(ApplicationIntentEndpoint::PresentationSelect)
            && self.pending.is_none()
            && !self.gallery_admission_blocked()
        {
            self.retry_gallery();
        }
        self.observe_gallery_display();
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::{ExploreImageMetadata, ExploreMode, PresentationSourceKind};
    use crate::presentation_surface::{record_drawn_detail, reset_test_releases, test_releases};
    use crate::view_model::test_support::{
        draw_surface, offer_explore, offered_explore, upscale_image,
    };

    #[test]
    fn every_page_returns_directly_to_explore_with_and_without_validation_results() {
        for origin in crate::generated::FEATURE_ID_VALUES.iter().copied() {
            for rebase in [false, true] {
                for results in [false, true] {
                    let (mut app, _) = viewer_app();
                    let explore = app.model.explore.snapshot.as_mut().unwrap();
                    explore.mode = ExploreMode::Gallery;
                    explore.selectedimage = None;
                    let mut gallery =
                        ExploreImageMetadata::fixture(explore, offered_explore().frame);
                    gallery.viewport.columns = 4;
                    gallery.viewport.rowcount = 3;
                    gallery.viewport.extent = gallery.frame.extent.clone();
                    crate::view_model::test_support::gallery_image_layout(&mut gallery);
                    offer_explore(&gallery, 6);
                    app.model.abandon_viewer();
                    if results {
                        app.model
                            .workflow
                            .validation
                            .as_mut()
                            .unwrap()
                            .sampleavailable[0] = true;
                    }
                    app.workspace.select(origin);
                    app.model.set_foreground_feature(origin);
                    if rebase {
                        app.rebase_page(FeatureId::Explore);
                    } else {
                        navigate(&mut app, FeatureId::Explore);
                    }
                    assert_eq!(
                        app.model.foreground_visual(),
                        Some(PresentationSourceKind::Explore)
                    );
                    assert!(GalleryIdentity::current(&app.model).is_some());
                    assert!(app.model.requested_upscale.is_none());
                    let mut late = app.model.workflow.validation.clone().unwrap();
                    late.sampleselectionrevision += 1;
                    app.model.reduce_event(
                        crate::generated::ApplicationEvent::ValidationValidationChanged(
                            crate::generated::ValidationChanged { snapshot: late },
                        ),
                    );
                    app.reconcile_surface_frame();
                    assert!(GalleryIdentity::current(&app.model).is_some());
                }
            }
        }
    }

    #[test]
    fn full_bootstrap_restores_only_the_exact_suspended_viewer() {
        use crate::generated::{ApplicationSnapshot, UpscaleKernel};
        for changed in 0..4 {
            let (mut app, _) = viewer_app();
            app.reconcile_viewer();
            let mut request = app.model.requested_upscale.clone().unwrap();
            request.kernel = UpscaleKernel::RealPlksr;
            app.model.request_upscale(request.clone());
            app.reconcile_viewer();
            let mut explore = app.model.explore.snapshot.clone().unwrap();
            let mut settings = app.model.settings_snapshot.clone().unwrap();
            let presentation = app.model.presentation.clone().unwrap();
            settings.settingsstate.currentview = if changed == 3 {
                FeatureId::Train
            } else {
                FeatureId::Explore
            };
            let mut image = offered_explore();
            if changed == 1 {
                image.frame.revision += 1;
                image.frame.cleanrevision += 1;
                explore.revision += 1;
            } else if changed == 2 {
                image.document.meaningidentity += 1;
                explore.revision += 1;
            }
            draw_surface(offer_explore(&image, 8));
            let snapshots = crate::generated::application_snapshot_defaults()
                .unwrap()
                .into_iter()
                .map(|fact| match fact.value {
                    ApplicationSnapshot::Explore(_) => {
                        ApplicationSnapshot::Explore(explore.clone())
                    }
                    ApplicationSnapshot::Settings(_) => {
                        ApplicationSnapshot::Settings(settings.clone())
                    }
                    ApplicationSnapshot::Presentation(_) => {
                        ApplicationSnapshot::Presentation(presentation.clone())
                    }
                    other => other,
                })
                .collect();
            app.retire_peer(UiError::transport("bootstrap identity test"));
            let (sender, mut receiver) = Connection::test_channel();
            drop(app.on_transport(TransportEvent::Connected(sender)));
            drop(app.on_presentation(Message::Surface(
                crate::presentation_surface::Notification::Drawn,
            )));
            assert!(receiver.try_recv().is_err());
            assert_eq!(
                app.model.notices.latest().unwrap().detail,
                "bootstrap identity test"
            );
            drop(app.on_transport(TransportEvent::Bootstrap(Bootstrap {
                input_epoch: 1,
                schema_fingerprint: crate::generated::SCHEMA_FINGERPRINT,
                snapshots,
            })));
            let mut stops = 0;
            let mut starts = 0;
            let mut stop_correlation = None;
            while let Ok(record) = receiver.try_recv() {
                if let crate::transport_connection::CapturedRecord::Intent(intent) = record {
                    if intent.endpoint_id
                        == crate::generated::application_intent_endpoint_stable_id(
                            ApplicationIntentEndpoint::UpscaleStop,
                        )
                    {
                        stops += 1;
                        stop_correlation = Some(intent.correlation);
                    } else if intent.endpoint_id
                        == crate::generated::application_intent_endpoint_stable_id(
                            ApplicationIntentEndpoint::UpscaleStart,
                        )
                    {
                        starts += 1;
                    }
                }
            }
            if let Some(correlation) = stop_correlation {
                settle_upscale_stop(&mut app, correlation);
                while let Ok(record) = receiver.try_recv() {
                    if let crate::transport_connection::CapturedRecord::Intent(intent) = record
                        && intent.endpoint_id
                            == crate::generated::application_intent_endpoint_stable_id(
                                ApplicationIntentEndpoint::UpscaleStart,
                            )
                    {
                        starts += 1;
                    }
                }
            }
            assert_eq!(stops, usize::from(changed != 0));
            assert_eq!(starts, usize::from(changed != 3));
            if changed == 3 {
                assert!(app.presentation.viewer.is_none());
                assert!(app.model.requested_upscale.is_none());
            } else {
                let restored = app.model.requested_upscale.as_ref().unwrap();
                assert_eq!(
                    restored.kernel,
                    if changed == 0 {
                        UpscaleKernel::RealPlksr
                    } else {
                        UpscaleKernel::Default
                    }
                );
                assert_eq!(restored.source, image.frame);
                assert_eq!(restored.document, image.document);
                assert_eq!(app.model.sent_upscale.as_ref(), Some(restored));
            }
        }
    }

    #[test]
    fn direct_viewer_replacement_uses_one_abandonment_before_basic_dispatch() {
        let (mut app, _) = viewer_app();
        app.reconcile_viewer();
        let mut request = app.model.requested_upscale.clone().unwrap();
        request.kernel = crate::generated::UpscaleKernel::RealPlksr;
        app.model.request_upscale(request);
        app.reconcile_viewer();
        let snapshot = app.model.explore.snapshot.as_mut().unwrap();
        snapshot.selectedimage = Some(1);
        snapshot.revision += 1;
        let mut image = offered_explore();
        image.selectedimage = snapshot.selectedimage;
        image.frame.revision += 1;
        image.frame.cleanrevision += 1;
        draw_surface(offer_explore(&image, 8));
        let (sender, mut receiver) = Connection::test_channel();
        app.connection = Some(sender);
        app.reconcile_presentation(false);
        let requested = app.model.requested_upscale.clone().unwrap();
        assert_eq!(requested.kernel, crate::generated::UpscaleKernel::Default);
        assert_eq!(app.presentation.viewer.unwrap().1, 1);
        assert!(app.model.sent_upscale.is_none());
        let crate::transport_connection::CapturedRecord::Intent(stop) =
            receiver.try_recv().expect("expected replacement Stop")
        else {
            panic!("expected replacement Stop intent");
        };
        assert_eq!(
            stop.endpoint_id,
            crate::generated::application_intent_endpoint_stable_id(
                ApplicationIntentEndpoint::UpscaleStop
            )
        );
        settle_upscale_stop(&mut app, stop.correlation);
        assert_eq!(app.model.sent_upscale.as_ref(), Some(&requested));
        let start = loop {
            let crate::transport_connection::CapturedRecord::Intent(intent) =
                receiver.try_recv().expect("expected replacement Basic")
            else {
                continue;
            };
            if intent.endpoint_id
                == crate::generated::application_intent_endpoint_stable_id(
                    ApplicationIntentEndpoint::UpscaleStart,
                )
            {
                break intent;
            }
        };
        assert_eq!(
            start,
            crate::generated::encode_upscale_Start(start.correlation, requested).record
        );
        assert!(receiver.try_recv().is_err());
    }

    #[test]
    fn viewer_owner_auto_runs_basic_once_and_abandons_only_on_departure() {
        let (mut app, _) = viewer_app();
        app.reconcile_viewer();
        let request = app.model.requested_upscale.clone().unwrap();
        assert_eq!(request.kernel, crate::generated::UpscaleKernel::Default);
        app.model.request_upscale(crate::generated::UpscaleRequest {
            kernel: crate::generated::UpscaleKernel::RealPlksr,
            ..request.clone()
        });
        app.reconcile_viewer();
        assert_eq!(
            app.model.requested_upscale.as_ref().unwrap().kernel,
            crate::generated::UpscaleKernel::RealPlksr
        );
        assert!(matches!(
            app.presentation
                .reconcile_viewer(&app.model, FeatureId::Train),
            Some(ViewerOutcome::Abandoned)
        ));
        assert!(
            app.presentation
                .reconcile_viewer(&app.model, FeatureId::Train)
                .is_none()
        );
        assert!(matches!(
            app.presentation
                .reconcile_viewer(&app.model, FeatureId::Explore),
            Some(ViewerOutcome::Opened(crate::generated::UpscaleRequest {
                kernel: crate::generated::UpscaleKernel::Default,
                ..
            }))
        ));
    }

    #[test]
    fn navigation_accumulates_while_another_explore_request_is_pending() {
        let (mut app, _) = viewer_app();
        let (sender, _receiver) = Connection::test_channel();
        app.connection = Some(sender);
        app.model
            .explore
            .snapshot
            .as_mut()
            .unwrap()
            .order
            .matchingcount = 300;
        app.model
            .begin_intent(ApplicationIntentEndpoint::ExploreUpdateDetail)
            .unwrap();
        for (outcome, expected) in [
            (crate::view::explore::Outcome::NextRequested, 1),
            (crate::view::explore::Outcome::PreviousRequested, 0),
            (crate::view::explore::Outcome::NextRequested, 1),
            (crate::view::explore::Outcome::NextRequested, 2),
            (crate::view::explore::Outcome::PreviousRequested, 1),
        ] {
            drop(app.on_explore(outcome));
            assert_eq!(app.model.explore.navigation_offset, expected);
        }
        drop(app.on_explore(crate::view::explore::Outcome::ImageSelected(0)));
        assert_eq!(app.model.explore.navigation_offset, 0);
        for _ in 0..300 {
            drop(app.on_explore(crate::view::explore::Outcome::PreviousRequested));
        }
        assert_eq!(app.model.explore.navigation_offset, 0);
    }

    #[test]
    fn upscale_actions_use_the_selected_source_while_older_pixels_remain_displayed() {
        for next_image in [false, true] {
            for kernel in crate::generated::UPSCALE_KERNEL_VALUES.iter().copied() {
                let (mut app, retained) = viewer_app();
                let (sender, _receiver) = Connection::test_channel();
                app.connection = Some(sender);
                app.reconcile_viewer();
                let previous = app.model.viewer_upscale_request(kernel).unwrap();
                record_draw(
                    &app,
                    retained,
                    [0, 0, retained.content_width, retained.content_height],
                );
                let snapshot = app.model.explore.snapshot.as_mut().unwrap();
                snapshot.revision += 1;
                let mut image = offered_explore();
                image.frame.revision += 1;
                image.frame.cleanrevision += 1;
                if next_image {
                    snapshot.selectedimage = snapshot.selectedimage.map(|index| index + 1);
                }
                image.selectedimage = snapshot.selectedimage;
                // A newer native offer is eligible for drawing immediately. The action
                // still belongs to the last draw until the new selection is encoded.
                let offered = stage_explore(&image, 7);
                app.present_native_frame(offered);
                let next = crate::presentation_surface::metadata::surface(offered).unwrap();
                assert_eq!(
                    app.model
                        .viewer_upscale_request(kernel)
                        .as_ref()
                        .map(|r| &r.source),
                    (!next_image).then_some(&previous.source)
                );
                draw_surface(next);
                let expected = crate::generated::UpscaleRequest {
                    source: image.frame.clone(),
                    document: image.document.clone(),
                    kernel,
                };
                app.reconcile_viewer();
                drop(app.on_explore(crate::view::explore::Outcome::UpscaleRequested(kernel)));
                assert_eq!(app.model.requested_upscale, Some(expected));
                assert!(app.model.notices.is_empty(), "{:?}", app.model.notices);
                assert_eq!(
                    crate::presentation_surface::metadata::product(retained),
                    Some(previous.source)
                );
            }
        }
    }

    #[test]
    fn original_toggles_preserve_pending_failed_and_completed_upscale_identity() {
        for kernel in crate::generated::UPSCALE_KERNEL_VALUES.iter().copied() {
            for status in 0..3 {
                let (mut app, _) = viewer_app();
                app.reconcile_viewer();
                let request = crate::generated::UpscaleRequest {
                    kernel,
                    ..app.model.requested_upscale.clone().unwrap()
                };
                app.model.requested_upscale = Some(request.clone());
                app.model.sent_upscale = Some(request.clone());
                let native = app.model.upscale_snapshot.as_mut().unwrap();
                native.kernel = kernel;
                native.busy = status == 0;
                native.ready = status == 2;
                native.pending = (status == 0).then_some(request.clone());
                let method = &mut native.methods[kernel as usize];
                method.available = true;
                method.failed = status == 1;
                method.failure = (status == 1).then_some(request.clone());
                method.completed = (status == 2).then_some(request.clone());
                let native = native.clone();
                assert_eq!(app.model.current_upscale().is_some(), status == 2);
                let identity = app.presentation.viewer;
                let (sender, mut receiver) = Connection::test_channel();
                app.connection = Some(sender);
                for original in [true, false, true] {
                    app.workspace
                        .explore_state_for_test()
                        .choose_detail_original(original);
                    drop(app.on_explore(crate::view::explore::Outcome::DetailUpdated(
                        crate::generated::ExploreDetailUpdate {
                            showoriginaldimensions: original,
                        },
                    )));
                    app.reconcile_viewer();
                    app.dispatch_viewer_desired();
                    while let Ok(record) = receiver.try_recv() {
                        if let crate::transport_connection::CapturedRecord::Intent(intent) = record
                        {
                            assert_ne!(
                                intent.endpoint_id,
                                crate::generated::application_intent_endpoint_stable_id(
                                    ApplicationIntentEndpoint::UpscaleStart
                                )
                            );
                            assert_ne!(
                                intent.endpoint_id,
                                crate::generated::application_intent_endpoint_stable_id(
                                    ApplicationIntentEndpoint::UpscaleStop
                                )
                            );
                            if intent.endpoint_id
                                == crate::generated::application_intent_endpoint_stable_id(
                                    ApplicationIntentEndpoint::ExploreUpdateDetail,
                                )
                            {
                                let mut accepted = app.model.explore.snapshot.clone().unwrap();
                                accepted.revision += 1;
                                accepted.detail.showoriginaldimensions = original;
                                app.reduce_reply(IntentReply {
                                    correlation: intent.correlation,
                                    result: Ok(crate::application_codec::IntoApplicationValue::into_application_transport_value(accepted)),
                                });
                            }
                        }
                    }
                    assert_eq!(app.model.requested_upscale.as_ref(), Some(&request));
                    assert_eq!(app.model.sent_upscale.as_ref(), Some(&request));
                    assert_eq!(app.model.upscale_snapshot.as_ref(), Some(&native));
                    assert_eq!(app.presentation.viewer, identity);
                }
            }
        }
    }

    #[test]
    fn viewer_dispatch_queues_latest_while_native_upscale_is_busy() {
        let (mut app, basic, start_correlation, mut receiver) = dispatch_automatic_basic();

        let mut busy = accept_upscale_start(&mut app, start_correlation, basic.clone());
        assert_presentation_selection(&mut receiver, basic.source.source.clone());
        assert!(receiver.try_recv().is_err());

        let shift_lut = crate::generated::UpscaleRequest {
            kernel: crate::generated::UpscaleKernel::ShiftLut,
            ..basic.clone()
        };
        app.model.request_upscale(shift_lut.clone());
        app.dispatch_viewer_desired();
        let crate::transport_connection::CapturedRecord::Intent(shift_start) = receiver
            .try_recv()
            .expect("expected ShiftLUT while native work remains busy")
        else {
            panic!("expected ShiftLUT intent");
        };
        assert_eq!(
            shift_start,
            crate::generated::encode_upscale_Start(shift_start.correlation, shift_lut.clone())
                .record
        );

        let latest = crate::generated::UpscaleRequest {
            kernel: crate::generated::UpscaleKernel::RealPlksr,
            ..basic
        };
        app.model.request_upscale(latest.clone());
        app.dispatch_viewer_desired();
        assert!(receiver.try_recv().is_err());

        busy.revision += 1;
        busy.pending = Some(shift_lut);
        app.reduce_reply(IntentReply {
            correlation: shift_start.correlation,
            result: Ok(
                crate::application_codec::IntoApplicationValue::into_application_transport_value(
                    busy,
                ),
            ),
        });
        let crate::transport_connection::CapturedRecord::Intent(start) =
            receiver.try_recv().expect("expected latest method")
        else {
            panic!("expected latest method intent");
        };
        assert_eq!(latest.kernel, crate::generated::UpscaleKernel::RealPlksr);
        assert_eq!(
            start,
            crate::generated::encode_upscale_Start(start.correlation, latest).record
        );
        assert!(receiver.try_recv().is_err());
    }

    #[test]
    fn viewer_stop_waits_for_the_inflight_start_without_reporting_busy() {
        let (mut app, basic, start_correlation, mut receiver) = dispatch_automatic_basic();

        app.abandon_viewer();
        assert!(app.presentation.stop_requested);
        assert!(app.model.notices.is_empty());
        assert!(receiver.try_recv().is_err());

        accept_upscale_start(&mut app, start_correlation, basic.clone());
        let crate::transport_connection::CapturedRecord::Intent(stop) =
            receiver.try_recv().expect("expected deferred Stop")
        else {
            panic!("expected Stop intent");
        };
        assert_eq!(
            stop,
            crate::generated::encode_upscale_Stop(stop.correlation).record
        );
        assert_presentation_selection(&mut receiver, basic.source.source.clone());
        assert!(!app.presentation.stop_requested);
        assert!(app.model.notices.is_empty());

        app.dispatch_viewer_desired();
        assert!(app.model.notices.is_empty());
        assert!(receiver.try_recv().is_err());
        settle_upscale_stop(&mut app, stop.correlation);
        assert!(app.model.notices.is_empty());
        let latest = app.model.requested_upscale.clone().unwrap();
        let crate::transport_connection::CapturedRecord::Intent(start) = receiver
            .try_recv()
            .expect("expected restart after Stop settled")
        else {
            panic!("expected Start intent");
        };
        assert_eq!(
            start,
            crate::generated::encode_upscale_Start(start.correlation, latest).record
        );
        assert!(app.model.notices.is_empty());
        assert!(receiver.try_recv().is_err());
    }

    #[test]
    fn same_route_settings_and_same_image_updates_preserve_method_in_both_orders() {
        for settings_first in [false, true] {
            let (mut app, _) = viewer_app();
            app.reconcile_viewer();
            let source = offered_explore().frame;
            app.model.request_upscale(crate::generated::UpscaleRequest {
                source,
                kernel: crate::generated::UpscaleKernel::ShiftLut,
                document: offered_explore().document,
            });
            app.model.sent_upscale = app.model.requested_upscale.clone();
            let (sender, mut receiver) = Connection::test_channel();
            app.connection = Some(sender);
            app.model
                .settings_snapshot
                .as_mut()
                .unwrap()
                .settingsstate
                .currentview = FeatureId::Explore;
            let mut revised = app.model.explore.snapshot.clone().unwrap();
            revised.revision += 1;
            let mut revised_image = offered_explore();
            revised_image.frame.revision += 1;
            revised_image.frame.cleanrevision += 1;
            let revised_frame = revised_image.frame.clone();
            for settings in [settings_first, !settings_first] {
                if settings {
                    app.settle_settings_reply(None, true, true);
                    app.reconcile_presentation(false);
                } else {
                    draw_surface(offer_explore(&revised_image, 8));
                    app.reduce_event(SystemEvent {
                        state_revision: revised.revision,
                        delivery: crate::generated::EventDelivery::LatestState,
                        event: crate::generated::ApplicationEvent::ExploreExploreChanged(
                            crate::generated::ExploreChanged {
                                snapshot: revised.clone(),
                            },
                        ),
                    });
                }
            }
            let requested = app.model.requested_upscale.clone().unwrap();
            assert_eq!(requested.kernel, crate::generated::UpscaleKernel::ShiftLut);
            assert_eq!(requested.source, revised_frame);
            assert_eq!(app.presentation.viewer, Some((revised.dataset.identity, 0)));
            assert_eq!(app.model.sent_upscale.as_ref(), Some(&requested));
            let mut dispatched = false;
            while let Ok(crate::transport_connection::CapturedRecord::Intent(intent)) =
                receiver.try_recv()
            {
                if intent.endpoint_id
                    == crate::generated::application_intent_endpoint_stable_id(
                        ApplicationIntentEndpoint::UpscaleStart,
                    )
                {
                    assert_eq!(
                        intent,
                        crate::generated::encode_upscale_Start(
                            intent.correlation,
                            requested.clone()
                        )
                        .record
                    );
                    dispatched = true;
                } else if intent.endpoint_id
                    == crate::generated::application_intent_endpoint_stable_id(
                        ApplicationIntentEndpoint::PresentationSelect,
                    )
                {
                    let admitted = app.model.presentation.clone().unwrap();
                    app.model.reduce_reply(
                        intent.correlation,
                        Ok(crate::generated::ApplicationReply::PresentationSelect(
                            admitted,
                        )),
                    );
                }
            }
            assert!(dispatched);
            let mut completed = app.model.upscale_snapshot.clone().unwrap();
            completed.revision += 1;
            completed.ready = true;
            completed.busy = false;
            completed.pending = None;
            completed.kernel = requested.kernel;
            let derived = upscale_image(&requested, 19);
            completed.methods[1].available = true;
            completed.methods[1].completed = Some(requested);
            app.reduce_event(SystemEvent {
                state_revision: completed.revision,
                delivery: crate::generated::EventDelivery::LatestState,
                event: crate::generated::ApplicationEvent::UpscaleUpscaleChanged(
                    crate::generated::UpscaleChanged {
                        snapshot: completed.clone(),
                    },
                ),
            });
            let shown = crate::view_model::test_support::product_surface(
                &derived.frame,
                crate::presentation_surface::metadata::encode_product(
                    crate::generated::ApplicationSystem::Upscale,
                    derived.clone(),
                ),
                Some(crate::presentation_surface::metadata::encode_product(
                    crate::generated::ApplicationSystem::Explore,
                    revised_image,
                )),
                12,
            );
            draw_surface(shown);
            assert_eq!(app.model.viewed_explore_frame(), Some(derived.frame));
        }
    }

    #[test]
    fn authoritative_reset_and_failed_route_edit_abandon_and_reenter_the_same_image() {
        for reset in [false, true] {
            let (mut app, _) = viewer_app();
            let image = offered_explore();
            app.reconcile_viewer();
            let (sender, mut receiver) = Connection::test_channel();
            app.connection = Some(sender);
            app.model
                .settings_snapshot
                .as_mut()
                .unwrap()
                .settingsstate
                .currentview = FeatureId::Train;
            app.settle_settings_reply(
                Some(if reset {
                    ApplicationIntentEndpoint::SettingsReset
                } else {
                    ApplicationIntentEndpoint::SettingsUpdate
                }),
                reset,
                reset,
            );
            assert_viewer_departed(&app);
            let mut stop_correlation = None;
            let mut stopped = false;
            while let Ok(crate::transport_connection::CapturedRecord::Intent(intent)) =
                receiver.try_recv()
            {
                if intent.endpoint_id
                    == crate::generated::application_intent_endpoint_stable_id(
                        ApplicationIntentEndpoint::UpscaleStop,
                    )
                {
                    stopped = true;
                    stop_correlation = Some(intent.correlation);
                }
            }
            assert!(stopped);
            settle_upscale_stop(
                &mut app,
                stop_correlation.expect("expected authoritative route Stop"),
            );
            navigate(&mut app, FeatureId::Explore);
            let surface = offer_explore(&image, 7);
            app.present_native_frame(surface.frame.unwrap());
            draw_surface(surface);
            drop(app.on_presentation(Message::Surface(
                crate::presentation_surface::Notification::Drawn,
            )));
            let request = app.model.requested_upscale.as_ref().unwrap();
            assert_eq!(request.kernel, crate::generated::UpscaleKernel::Default);
            assert_eq!(app.model.sent_upscale.as_ref(), Some(request));
        }
    }

    fn record_draw(app: &App, frame: FrameReady, crop: [u32; 4]) {
        let surface = app.presentation.surface.unwrap();
        assert!(frame.belongs_to(surface));
        record_drawn_detail(
            Surface {
                frame: Some(frame),
                viewer_identity: app.model.explore.snapshot.as_ref().and_then(|snapshot| {
                    snapshot
                        .selectedimage
                        .map(|image| (snapshot.dataset.identity, u64::from(image)))
                }),
                crop: (crop != [0, 0, frame.content_width, frame.content_height]).then_some(crop),
                display_extent: (crop != [0, 0, frame.content_width, frame.content_height]).then(
                    || {
                        let source = offered_explore().frame.sourceextent;
                        (source.width, source.height)
                    },
                ),
                ..surface
            },
            crop,
        );
    }

    fn viewer_app() -> (App, FrameReady) {
        reset_test_releases();
        let (mut app, task) = crate::app::boot();
        drop(task);
        let (model, frame) = crate::view_model::test_support::explore_presentation();
        app.model = model;
        app.workspace.select(FeatureId::Explore);
        app.presentation.surface =
            crate::presentation_surface::metadata::surface(frame).map(|surface| Surface {
                frame: None,
                ..surface
            });
        app.reconcile_surface_frame();
        app.model.observe_explore_action(frame);
        draw_surface(crate::presentation_surface::metadata::surface(frame).unwrap());
        (app, frame)
    }

    #[test]
    fn automatic_basic_reconciles_the_exact_draw_and_authoritative_selection_in_either_order() {
        use crate::generated::{ApplicationEvent, ApplicationSystem, EventDelivery};
        use crate::presentation_surface::{Notification, clear_drawn_detail, metadata};
        use crate::view_model::test_support::{product_surface, validation_image_metadata};
        for route in [FeatureId::Explore, FeatureId::Validate] {
            for draw_first in [false, true] {
                let (mut app, initial) = viewer_app();
                clear_drawn_detail();
                app.workspace.select(route);
                app.model.set_foreground_feature(route);
                let (surface, event, revision) = if route == FeatureId::Explore {
                    let mut selected = app.model.explore.snapshot.clone().unwrap();
                    selected.revision += 2;
                    app.model.explore.snapshot.as_mut().unwrap().selectedimage = None;
                    app.model.explore.snapshot.as_mut().unwrap().mode = ExploreMode::Gallery;
                    (
                        metadata::surface(initial).unwrap(),
                        ApplicationEvent::ExploreExploreChanged(crate::generated::ExploreChanged {
                            snapshot: selected.clone(),
                        }),
                        selected.revision,
                    )
                } else {
                    let mut image = validation_image_metadata();
                    let sample = image.samples[0].clone();
                    image.selected = Some(sample.identity.clone());
                    image.detail = true;
                    image.frame.extent = sample.pixelextent;
                    image.frame.content = sample.content;
                    image.frame.sourceextent = sample.sourceextent;
                    image.samples[0].crop = image.frame.content.clone();
                    let mut selected = app.model.workflow.validation.clone().unwrap();
                    selected.detail = true;
                    selected.contentidentity = image.contentidentity;
                    selected.selected = image.selected.clone();
                    selected.sampleselectionrevision += 1;
                    (
                        product_surface(
                            &image.frame,
                            metadata::encode_product(ApplicationSystem::Validation, image.clone()),
                            None,
                            12,
                        ),
                        ApplicationEvent::ValidationValidationChanged(
                            crate::generated::ValidationChanged {
                                snapshot: selected.clone(),
                            },
                        ),
                        selected.sampleselectionrevision,
                    )
                };
                let expected = metadata::product(surface.frame.unwrap()).unwrap();
                let (connection, mut outgoing) = Connection::test_channel();
                app.connection = Some(connection);
                for draw in [draw_first, !draw_first] {
                    if draw {
                        draw_surface(surface);
                        drop(app.on_presentation(Message::Surface(Notification::Drawn)));
                        if draw_first && route == FeatureId::Explore {
                            // Graphics can complete before the command's busy
                            // reply, which still describes the prior selection.
                            let mut admitted = app.model.explore.snapshot.clone().unwrap();
                            admitted.revision += 1;
                            admitted.busy = true;
                            app.reduce_event(SystemEvent {
                                state_revision: admitted.revision,
                                event: ApplicationEvent::ExploreExploreChanged(
                                    crate::generated::ExploreChanged { snapshot: admitted },
                                ),
                                delivery: EventDelivery::LatestState,
                            });
                        }
                    } else {
                        app.reduce_event(SystemEvent {
                            state_revision: revision,
                            event: event.clone(),
                            delivery: if route == FeatureId::Validate {
                                EventDelivery::Critical
                            } else {
                                EventDelivery::LatestState
                            },
                        });
                    }
                }
                drop(app.on_presentation(Message::Surface(Notification::Drawn)));
                let desired = app
                    .model
                    .sent_upscale
                    .as_ref()
                    .expect("the last event starts Basic");
                assert_eq!(desired.source, expected);
                assert_eq!(desired.kernel, crate::generated::UpscaleKernel::Default);
                let mut starts = 0;
                while let Ok(crate::transport_connection::CapturedRecord::Intent(intent)) =
                    outgoing.try_recv()
                {
                    if intent.endpoint_id
                        == crate::generated::application_intent_endpoint_stable_id(
                            ApplicationIntentEndpoint::UpscaleStart,
                        )
                    {
                        assert_eq!(
                            intent,
                            crate::generated::encode_upscale_Start(
                                intent.correlation,
                                desired.clone()
                            )
                            .record
                        );
                        starts += 1;
                    }
                }
                assert_eq!(starts, 1);
                if route == FeatureId::Explore {
                    assert!(app.model.annotation_open_available());
                }
            }
        }
    }

    fn dispatch_automatic_basic() -> (
        App,
        crate::generated::UpscaleRequest,
        u64,
        crate::transport_connection::Capture,
    ) {
        let (mut app, _) = viewer_app();
        app.reconcile_viewer();
        let basic = app.model.requested_upscale.clone().unwrap();
        let (sender, mut receiver) = Connection::test_channel();
        app.connection = Some(sender);
        app.dispatch_viewer_desired();
        let crate::transport_connection::CapturedRecord::Intent(start) =
            receiver.try_recv().expect("expected automatic Basic")
        else {
            panic!("expected automatic Basic intent");
        };
        assert_eq!(
            start,
            crate::generated::encode_upscale_Start(start.correlation, basic.clone()).record
        );
        (app, basic, start.correlation, receiver)
    }

    fn accept_upscale_start(
        app: &mut App,
        correlation: u64,
        request: crate::generated::UpscaleRequest,
    ) -> crate::generated::UpscaleSnapshot {
        let mut busy = app.model.upscale_snapshot.clone().unwrap();
        busy.revision += 1;
        busy.busy = true;
        busy.pending = Some(request);
        app.reduce_reply(IntentReply {
            correlation,
            result: Ok(
                crate::application_codec::IntoApplicationValue::into_application_transport_value(
                    busy.clone(),
                ),
            ),
        });
        busy
    }

    fn assert_presentation_selection(
        receiver: &mut crate::transport_connection::Capture,
        source: crate::generated::PresentationSourceIdentity,
    ) {
        let crate::transport_connection::CapturedRecord::Intent(selection) = receiver
            .try_recv()
            .expect("expected presentation selection")
        else {
            panic!("expected presentation intent");
        };
        assert_eq!(
            selection,
            crate::generated::encode_presentation_Select(selection.correlation, source).record
        );
    }

    #[test]
    fn explore_stop_retires_previews_and_pending_actions_while_draws_settle() {
        for direct_sampling in [false, true] {
            let (mut app, mut frame) = viewer_app();
            frame.direct_sampling = direct_sampling;
            let (sender, _receiver) = Connection::test_channel();
            app.connection = Some(sender);
            install_next(&app, frame);
            app.present_native_frame(frame);
            let read = crate::presentation_surface::test_sample_read(frame);
            app.model.explore.desired_selection = Some(2);
            app.model.explore.navigation_offset = 1;
            app.model.explore.desired_open = true;
            assert!(app.model.explore_stop_available());
            drop(app.on_explore(crate::view::explore::Outcome::StopRequested));
            assert!(app.model.explore_stopping());
            assert!(!app.model.explore.desired_open);
            assert_eq!(app.model.explore.desired_selection, None);
            assert_eq!(app.model.explore.navigation_offset, 0);
            assert!(app.model.requested_upscale.is_none());
            assert!(app.model.presentation_refresh().is_none());
            assert!(crate::presentation_surface::retained_surface().is_none());
            app.reconcile_viewer();
            assert!(app.model.requested_upscale.is_none());
            assert!(test_releases().is_empty());
            drop(read);
            assert_eq!(test_releases(), vec![frame]);
        }
    }

    #[test]
    fn logical_empty_and_missing_snapshots_cannot_retire_physical_samples() {
        for direct_sampling in [false, true] {
            for condition in 0..4 {
                let (mut app, mut frame) = viewer_app();
                frame.direct_sampling = direct_sampling;
                let (sender, _receiver) = Connection::test_channel();
                app.connection = Some(sender);
                app.reconcile_viewer();
                install_next(&app, frame);
                app.present_native_frame(frame);
                let retained = app.presentation.surface().unwrap();
                app.presentation.retained = Some(retained);
                let read = crate::presentation_surface::test_sample_read(frame);
                let explore = app.model.explore.snapshot.as_mut().unwrap();
                explore.ready = true;
                explore.mode = ExploreMode::Gallery;
                explore.order.matchingcount = 0;
                explore.revision += 1;
                match condition {
                    0 => explore.busy = true,
                    1 => explore.ready = false,
                    2 => app.model.explore.snapshot = None,
                    _ => app.model.presentation = None,
                }
                app.reconcile_viewer();
                app.presentation
                    .reconcile(&app.model, FeatureId::Explore, false)
                    .unwrap();
                let logical = if GalleryIdentity::current(&app.model).is_some() {
                    None // Gallery return retires obsolete logical Detail state.
                } else {
                    Some(retained)
                };
                assert_eq!(app.presentation.retained, logical);
                assert_eq!(app.presentation.pending, logical);
                assert!(test_releases().is_empty());
                app.presentation.discard();
                assert!(test_releases().is_empty());
                drop(read);
                assert_eq!(test_releases(), vec![frame]);
            }
        }
    }

    #[test]
    fn graphics_notifications_schedule_detail_and_empty_composition_without_application_events() {
        for empty in [false, true] {
            let (mut app, frame) = viewer_app();
            if empty {
                let mut metadata = offered_explore();
                metadata.mode = ExploreMode::Gallery;
                metadata.order.matchingcount = 0;
                metadata.order.visibleindices.clear();
                metadata.gallery.slots.clear();
                metadata.viewport.columns = 4;
                metadata.viewport.rowcount = 3;
                metadata.viewport.firstrow = 0;
                metadata.viewport.extent = metadata.frame.extent.clone();
                crate::view_model::test_support::gallery_image_layout(&mut metadata);
                crate::presentation_surface::metadata::install_explore(frame, &metadata);
            }
            app.model.explore.snapshot = None;
            app.model.presentation = None;
            let placeholder = app.presentation.surface();
            assert!(
                iced_runtime::task::into_stream(app.presentation.redraw(placeholder)).is_none()
            );
            let update = app.presentation.update(
                Message::Surface(crate::presentation_surface::Notification::Native(frame)),
                &app.model,
                app.workspace.active(),
            );
            assert!(update.redraw);
            assert!(
                iced_runtime::task::into_stream(app.presentation.redraw(placeholder)).is_some()
            );
            app.reconcile_surface_frame();
            let surface = app.presentation.surface();
            match crate::presentation_surface::explore_display(surface).unwrap() {
                crate::presentation_surface::ExploreDisplay::Gallery(shown, metadata) => {
                    assert!(empty);
                    assert_eq!(shown.frame, Some(frame));
                    assert_eq!(metadata.metadata.order.matchingcount, 0);
                }
                crate::presentation_surface::ExploreDisplay::Detail(shown, _) => {
                    assert!(!empty);
                    assert_eq!(shown.frame, Some(frame));
                }
            }
            let state = crate::view::explore::state::State::default();
            drop(crate::view::explore::view(
                &state,
                &app.model,
                app.settings.state(),
                surface,
                1200.0,
                crate::workspace_input::Binding::default(),
            ));
            assert!(test_releases().is_empty());
            // Import readiness and copy completion use the same independent wake path.
            assert!(
                app.presentation
                    .update(
                        Message::Surface(crate::presentation_surface::Notification::Drawn),
                        &app.model,
                        app.workspace.active(),
                    )
                    .redraw
            );
            assert!(
                app.presentation
                    .update(
                        Message::Surface(crate::presentation_surface::Notification::Copied(frame)),
                        &app.model,
                        app.workspace.active(),
                    )
                    .redraw
            );
            app.presentation.discard();
            assert!(iced_runtime::task::into_stream(app.presentation.redraw(surface)).is_some());
            assert!(iced_runtime::task::into_stream(app.presentation.redraw(None)).is_none());
            assert_eq!(test_releases(), vec![frame]);
        }
    }

    #[test]
    fn quiet_integration_keeps_real_presentation_without_surface_instrumentation() {
        let (mut app, frame) = viewer_app();
        app.config.integration = true;
        app.reconcile_surface_frame();
        assert!(!crate::integration_control::reporting_enabled());
        app.present_native_frame(frame);
        assert_eq!(app.presentation.surface().unwrap().frame, Some(frame));
        assert!(test_releases().is_empty());
        app.presentation.discard();
        assert_eq!(test_releases(), vec![frame]);
    }

    fn install_next(app: &App, frame: FrameReady) {
        let mut product = ExploreImageMetadata::fixture(
            app.model.explore.snapshot.as_ref().unwrap(),
            offered_explore().frame,
        );
        product.frame.revision = frame.content_sequence;
        product.frame.extent.width = frame.content_width;
        product.frame.extent.height = frame.content_height;
        crate::presentation_surface::metadata::install_explore(frame, &product);
    }

    fn stage_explore(image: &ExploreImageMetadata, order: u64) -> FrameReady {
        use crate::generated::ApplicationSystem;
        use crate::presentation_surface::metadata;
        crate::view_model::test_support::staged_product(
            &image.frame,
            metadata::encode_product(ApplicationSystem::Explore, image.clone()),
            None,
            order,
        )
        .frame
        .unwrap()
    }

    fn stage_method(
        output: &crate::generated::UpscaleImageMetadata,
        input: &ExploreImageMetadata,
        order: u64,
    ) -> FrameReady {
        use crate::generated::ApplicationSystem;
        use crate::presentation_surface::metadata;
        crate::view_model::test_support::staged_product(
            &output.frame,
            metadata::encode_product(ApplicationSystem::Upscale, output.clone()),
            Some(metadata::encode_product(
                ApplicationSystem::Explore,
                input.clone(),
            )),
            order,
        )
        .frame
        .unwrap()
    }

    #[test]
    fn cached_gallery_reselection_clears_detail_actions_with_an_encoder_read_in_flight() {
        use crate::presentation_surface::{metadata, test_sample_read};
        use crate::view_model::test_support::gallery_image_layout;
        let (mut app, _) = viewer_app();
        let mut detail = offered_explore();
        let mut gallery = detail.clone();
        gallery.mode = ExploreMode::Gallery;
        gallery.selectedimage = None;
        gallery.viewport = crate::generated::ExploreViewport {
            columns: 4,
            rowcount: 3,
            firstrow: 0,
            extent: gallery.frame.extent.clone(),
        };
        gallery_image_layout(&mut gallery);
        detail.frame.revision += 1;
        let publish = |app: &mut App, image: &ExploreImageMetadata, order| {
            let frame = stage_explore(image, order);
            app.present_native_frame(frame);
            frame
        };
        publish(&mut app, &gallery, 6);
        let old = publish(&mut app, &detail, 7);
        assert_eq!(
            app.model.selected_detail_source().unwrap().source,
            detail.frame
        );
        let encoder = test_sample_read(old);
        let current = publish(&mut app, &gallery, 8);
        assert_eq!(offered_explore().frame, gallery.frame);
        assert!(app.model.selected_detail_source().is_none());
        assert!(GalleryIdentity::current(&app.model).is_some_and(|id| id.frame == gallery.frame));
        assert_eq!(
            metadata::paired::<ExploreImageMetadata>(old).unwrap().frame,
            detail.frame
        );
        drop(encoder);
        assert_eq!(
            test_releases()
                .iter()
                .filter(|frame| **frame == old)
                .count(),
            1
        );
        assert_eq!(app.presentation.surface().unwrap().frame, Some(current));
        assert_eq!(offered_explore().frame, gallery.frame);
    }

    #[test]
    fn cached_method_reselection_uses_publication_order_and_the_exact_requested_input() {
        use crate::generated::{
            ApplicationSystem, UpscaleImageMetadata, UpscaleKernel, UpscaleRequest,
        };
        use crate::presentation_surface::{metadata, test_sample_read};
        use crate::view_model::test_support::staged_product;
        let (mut app, _) = viewer_app();
        let input = offered_explore();
        let make = |kernel, revision| {
            upscale_image(
                &UpscaleRequest {
                    source: input.frame.clone(),
                    document: input.document.clone(),
                    kernel,
                },
                revision,
            )
        };
        let a = make(UpscaleKernel::Default, 4);
        let b = make(UpscaleKernel::RealPlksr, 5);
        let publish = |app: &mut App, image: &UpscaleImageMetadata, order| {
            app.model.requested_upscale = Some(UpscaleRequest {
                source: input.frame.clone(),
                document: input.document.clone(),
                kernel: image.kernel,
            });
            app.model
                .set_foreground_visual(Some(PresentationSourceKind::Upscale));
            let frame = stage_method(image, &input, order);
            app.present_native_frame(frame);
            frame
        };
        publish(&mut app, &a, 6);
        let former = publish(&mut app, &b, 7);
        let encoder = test_sample_read(former);
        let current = publish(&mut app, &a, 8);
        assert_eq!(
            metadata::offered::<UpscaleImageMetadata>().unwrap().frame,
            a.frame
        );
        assert_eq!(
            metadata::paired::<UpscaleImageMetadata>(former)
                .unwrap()
                .frame,
            b.frame
        );
        let mut another = input.clone();
        another.frame.revision += 1;
        let mut delayed = a.clone();
        delayed.input = another.frame.clone();
        delayed.frame.revision += 7;
        app.present_native_frame(stage_method(&delayed, &another, 9));
        let validation = crate::view_model::test_support::validation_image_metadata();
        app.present_native_frame(
            staged_product(
                &validation.frame,
                metadata::encode_product(ApplicationSystem::Validation, validation.clone()),
                None,
                10,
            )
            .frame
            .unwrap(),
        );
        assert!(metadata::offered::<crate::generated::ValidationImageMetadata>().is_none());
        app.present_native_frame(stage_method(&b, &input, 4));
        assert_eq!(app.presentation.surface().unwrap().frame, Some(current));
        assert_eq!(
            metadata::offered::<UpscaleImageMetadata>().unwrap().kernel,
            a.kernel
        );
        drop(encoder);
        assert_eq!(
            test_releases()
                .iter()
                .filter(|frame| **frame == former)
                .count(),
            1
        );
    }

    #[test]
    fn viewer_can_select_the_cached_method_for_a_drawn_predecessor_of_the_direct_base() {
        use crate::generated::{UpscaleImageMetadata, UpscaleKernel};
        use crate::presentation_surface::{metadata, test_sample_read};
        let (mut app, drawn) = viewer_app();
        let (sender, _receiver) = Connection::test_channel();
        app.connection = Some(sender);
        app.present_native_frame(drawn);
        let drawn_read = test_sample_read(drawn);
        let input = offered_explore();
        let kernel = UpscaleKernel::RealPlksr;
        let request = app.model.viewer_upscale_request(kernel).unwrap();
        let cached = upscale_image(&request, 4);
        let state = app.model.upscale_snapshot.as_mut().unwrap();
        state.kernel = kernel;
        state.ready = true;
        state.methods[kernel as usize].available = true;
        state.methods[kernel as usize].completed = Some(request.clone());

        let mut next = input.clone();
        next.frame.revision += 1;
        let direct = stage_explore(&next, 7);
        app.present_native_frame(direct);
        let direct_read = test_sample_read(direct);
        assert!(app.model.select_viewer_upscale(kernel));
        assert_eq!(app.model.requested_upscale.as_ref(), Some(&request));
        assert_eq!(
            app.model.foreground_visual(),
            Some(PresentationSourceKind::Upscale)
        );
        app.retire_peer(UiError::transport(
            "control disconnected after method selection",
        ));
        drop(drawn_read);
        let selected = stage_method(&cached, &input, 8);
        app.present_native_frame(selected);
        assert_eq!(app.presentation.surface().unwrap().frame, Some(selected));
        assert_eq!(
            metadata::offered::<UpscaleImageMetadata>().unwrap().frame,
            cached.frame
        );
        assert_eq!(offered_explore().frame, next.frame);
        assert_eq!(
            metadata::offered_for::<ExploreImageMetadata>(&request.source)
                .unwrap()
                .frame,
            input.frame
        );
        assert_eq!(
            app.model.selected_detail_source().unwrap().source,
            next.frame
        );
        drop(direct_read);

        let mut superseded = cached.clone();
        superseded.kernel = UpscaleKernel::Default;
        let mut other_document = input.clone();
        other_document.document.meaningidentity += 1;
        let mut other_input = cached.clone();
        other_input.input = next.frame.clone();
        for (output, embedded, order) in [
            (&superseded, &input, 9),
            (&cached, &other_document, 11),
            (&other_input, &next, 13),
        ] {
            let rejected = stage_method(output, embedded, order);
            app.present_native_frame(rejected);
            assert_eq!(
                test_releases()
                    .iter()
                    .filter(|frame| **frame == rejected)
                    .count(),
                1
            );
            assert_eq!(app.presentation.surface().unwrap().frame, Some(selected));
        }
        app.abandon_viewer();
        let unrequested = stage_method(&cached, &input, 15);
        app.present_native_frame(unrequested);
        assert_eq!(
            test_releases()
                .iter()
                .filter(|frame| **frame == unrequested)
                .count(),
            1
        );
        assert_eq!(app.presentation.surface().unwrap().frame, Some(selected));
        app.presentation.retire_frame();
        for settled in [drawn, direct, selected] {
            assert_eq!(
                test_releases()
                    .iter()
                    .filter(|frame| **frame == settled)
                    .count(),
                1
            );
        }
    }

    #[test]
    fn nonvisual_pages_settle_late_explore_offers_and_keep_the_selected_action_until_withdrawal() {
        use crate::presentation_surface::{Notification, Withdrawal, metadata};
        for feature in [FeatureId::Train, FeatureId::Export] {
            let (mut app, direct) = viewer_app();
            app.present_native_frame(direct);
            let mut late = offered_explore();
            let expected = app.model.selected_detail_source().unwrap();
            let selection = metadata::explore_selection().unwrap();
            navigate(&mut app, feature);
            assert_eq!(app.workspace.active(), feature);
            late.frame.revision += 1;
            if feature == FeatureId::Train {
                late.mode = ExploreMode::Gallery;
                late.selectedimage = None;
                late.viewport = crate::generated::ExploreViewport {
                    columns: 4,
                    rowcount: 3,
                    firstrow: 0,
                    extent: late.frame.extent.clone(),
                };
                crate::view_model::test_support::gallery_image_layout(&mut late);
            } else {
                late.selectedimage = Some(1);
            }
            let rejected = stage_explore(&late, 7);
            app.present_native_frame(rejected);
            app.present_native_frame(rejected);
            assert_eq!(metadata::explore_selection().as_ref(), Some(&selection));
            assert_eq!(app.model.selected_detail_source().as_ref(), Some(&expected));
            assert!(metadata::surface(rejected).is_none());
            assert_eq!(
                test_releases()
                    .iter()
                    .filter(|frame| **frame == rejected)
                    .count(),
                1
            );

            drop(
                app.on_presentation(Message::Surface(Notification::Withdrawn(Withdrawal {
                    source: direct.content_session,
                    instance: expected.source.source.instance,
                    through: expected.source.revision,
                }))),
            );
            assert!(metadata::explore_selection().is_none());
            assert!(app.model.selected_detail_source().is_none());
        }
    }

    #[test]
    fn cached_detail_keeps_the_direct_original_dimensions_mapping_after_its_read_settles() {
        use crate::generated::{UpscaleKernel, UpscaleRequest, VisualExtent, VisualRegion};
        use crate::presentation_surface::{Notification, Withdrawal, metadata, test_sample_read};
        let (mut app, _) = viewer_app();
        let mut padded = offered_explore();
        padded.frame.revision += 1;
        padded.frame.content = VisualRegion {
            x: 32,
            y: 16,
            width: 480,
            height: 300,
        };
        padded.frame.sourceextent = VisualExtent {
            width: 320,
            height: 128,
        };
        padded.detail.showoriginaldimensions = false;
        let direct = stage_explore(&padded, 6);
        app.present_native_frame(direct);
        let request = UpscaleRequest {
            source: padded.frame.clone(),
            document: padded.document.clone(),
            kernel: UpscaleKernel::Default,
        };
        let method = upscale_image(&request, 4);
        let first = stage_method(&method, &padded, 7);
        app.present_native_frame(first);
        let initial = app.model.selected_detail_source().unwrap();
        assert_eq!(
            initial.crop,
            VisualRegion {
                x: 0,
                y: 0,
                width: 640,
                height: 480
            }
        );
        assert_eq!(initial.target, padded.frame.extent);

        let mut original = padded.clone();
        original.detail.showoriginaldimensions = true;
        let updated = stage_explore(&original, 8);
        app.present_native_frame(updated);
        let mapped = app.model.selected_detail_source().unwrap();
        assert_eq!(mapped.source, padded.frame);
        assert_eq!(mapped.crop, padded.frame.content);
        assert_eq!(
            mapped.target,
            VisualExtent {
                width: 480,
                height: 192
            }
        );
        let read = test_sample_read(updated);
        app.presentation.retire_frame();
        drop(read);
        assert!(metadata::surface(updated).is_none());
        assert_eq!(
            test_releases()
                .iter()
                .filter(|frame| **frame == updated)
                .count(),
            1
        );

        app.model.request_upscale(request);
        let replay = stage_method(&method, &padded, 9);
        app.present_native_frame(replay);
        assert_eq!(app.presentation.surface().unwrap().frame, Some(replay));
        assert!(
            !metadata::paired::<ExploreImageMetadata>(replay)
                .unwrap()
                .detail
                .showoriginaldimensions
        );
        navigate(&mut app, FeatureId::Annotate);
        assert!(metadata::surface(replay).is_none());
        assert_eq!(app.model.selected_detail_source().as_ref(), Some(&mapped));
        drop(
            app.on_presentation(Message::Surface(Notification::Withdrawn(Withdrawal {
                source: replay.content_session,
                instance: method.frame.source.instance,
                through: method.frame.revision,
            }))),
        );
        assert_eq!(app.model.selected_detail_source().as_ref(), Some(&mapped));
    }

    #[test]
    fn derived_only_explore_action_observes_both_its_output_and_input_withdrawal() {
        use crate::generated::{UpscaleKernel, UpscaleRequest};
        use crate::presentation_surface::{Notification, Withdrawal, metadata};
        for withdraw_output in [false, true] {
            let (mut app, _) = viewer_app();
            let input = offered_explore();
            metadata::binding_changed();
            drop(app.on_presentation(Message::Surface(Notification::BindingChanged)));
            assert!(app.model.selected_detail_source().is_none());
            let method = upscale_image(
                &UpscaleRequest {
                    source: input.frame.clone(),
                    document: input.document.clone(),
                    kernel: UpscaleKernel::Default,
                },
                3,
            );
            let derived = stage_method(&method, &input, 7);
            app.present_native_frame(derived);
            assert_eq!(app.presentation.surface().unwrap().frame, Some(derived));
            navigate(&mut app, FeatureId::Annotate);
            assert!(metadata::surface(derived).is_none());
            assert_eq!(
                app.model.selected_detail_source(),
                Some(crate::presentation_surface::explore_annotation_request(
                    &input
                ))
            );
            let withdrawn = if withdraw_output {
                &method.frame
            } else {
                &input.frame
            };
            drop(
                app.on_presentation(Message::Surface(Notification::Withdrawn(Withdrawal {
                    source: crate::generated::presentation_source_session(withdrawn.source.kind),
                    instance: withdrawn.source.instance,
                    through: withdrawn.revision,
                }))),
            );
            assert!(app.model.selected_detail_source().is_none());
        }
    }

    #[test]
    fn off_page_detail_withdrawal_preserves_an_unrelated_admitted_surface() {
        use crate::generated::ApplicationSystem;
        use crate::presentation_surface::{Notification, Withdrawal, metadata, test_sample_read};
        use crate::view_model::test_support::{staged_product, validation_image_metadata};
        for binding_loss in [false, true] {
            let (mut app, old) = viewer_app();
            app.present_native_frame(old);
            let encoder = test_sample_read(old);
            app.presentation.retire_frame();
            app.workspace.select(FeatureId::Validate);
            app.model.set_foreground_feature(FeatureId::Validate);
            let validation = validation_image_metadata();
            let frame = staged_product(
                &validation.frame,
                metadata::encode_product(ApplicationSystem::Validation, validation.clone()),
                None,
                7,
            )
            .frame
            .unwrap();
            app.present_native_frame(frame);
            assert!(app.model.selected_detail_source().is_some());
            assert!(metadata::paired::<ExploreImageMetadata>(old).is_some());
            if binding_loss {
                metadata::binding_changed();
                drop(app.on_presentation(Message::Surface(Notification::BindingChanged)));
                assert!(app.presentation.surface().is_none());
            } else {
                drop(
                    app.on_presentation(Message::Surface(Notification::Withdrawn(Withdrawal {
                        source: old.content_session,
                        instance: 1,
                        through: old.content_sequence,
                    }))),
                );
                let drawable = app.presentation.surface().unwrap();
                assert_eq!(drawable.frame, Some(frame));
                draw_surface(drawable);
                assert_eq!(
                    crate::presentation_surface::drawn_detail(),
                    Some((drawable, drawable.content_region()))
                );
                assert!(!test_releases().contains(&frame));
                assert_eq!(
                    metadata::offered::<crate::generated::ValidationImageMetadata>()
                        .unwrap()
                        .frame,
                    validation.frame
                );
            }
            assert!(app.model.selected_detail_source().is_none());
            assert!(metadata::paired::<ExploreImageMetadata>(old).is_none());
            assert!(!test_releases().contains(&old));
            drop(encoder);
            assert_eq!(
                test_releases()
                    .iter()
                    .filter(|frame| **frame == old)
                    .count(),
                1
            );
        }
    }

    #[test]
    fn a_delayed_source_cutoff_keeps_a_derived_successor_in_another_arena() {
        use crate::generated::{ApplicationSystem, UpscaleKernel, UpscaleRequest};
        use crate::presentation_surface::{Notification, Withdrawal, metadata, test_sample_read};
        let (mut app, old) = viewer_app();
        app.present_native_frame(old);
        let encoder = test_sample_read(old);
        let mut next = offered_explore();
        next.frame.revision += 1;
        let direct = offer_explore(&next, 7).frame.unwrap();
        app.present_native_frame(direct);
        let request = UpscaleRequest {
            source: next.frame.clone(),
            document: next.document.clone(),
            kernel: UpscaleKernel::Default,
        };
        let derived = upscale_image(&request, 1);
        app.model.requested_upscale = Some(request);
        app.model
            .set_foreground_visual(Some(PresentationSourceKind::Upscale));
        let replacement = FrameReady {
            low: old.low + 1,
            content_session: crate::generated::presentation_source_session(
                PresentationSourceKind::Upscale,
            ),
            content_sequence: derived.frame.revision,
            content_width: derived.frame.extent.width,
            content_height: derived.frame.extent.height,
            presentation_revision: 8,
            ..old
        };
        metadata::install(
            replacement,
            replacement.content_width,
            replacement.content_height,
            8,
            &metadata::encode(
                derived.frame.clone(),
                metadata::encode_product(ApplicationSystem::Upscale, derived),
                Some(metadata::encode_product(
                    ApplicationSystem::Explore,
                    next.clone(),
                )),
            ),
        )
        .unwrap();
        app.present_native_frame(replacement);
        let cutoff = Withdrawal {
            source: old.content_session,
            instance: 1,
            through: old.content_sequence,
        };
        drop(app.on_presentation(Message::Surface(Notification::Withdrawn(cutoff))));
        assert_eq!(app.presentation.surface().unwrap().frame, Some(replacement));
        assert_eq!(
            app.model.selected_detail_source().unwrap().source,
            next.frame
        );
        assert!(metadata::surface(old).is_none());
        assert!(!test_releases().contains(&old));
        drop(encoder);
        assert_eq!(
            test_releases()
                .iter()
                .filter(|frame| **frame == old)
                .count(),
            1
        );
    }

    #[test]
    fn authoritative_withdrawal_removes_the_old_page_texture_and_preserves_an_encoded_reader() {
        use crate::presentation_surface::{Notification, Withdrawal};
        let (mut app, old) = viewer_app();
        let old_surface = crate::presentation_surface::metadata::surface(old).unwrap();
        app.present_native_frame(old);
        app.model.observe_explore_action(old);
        app.presentation.retained = Some(old_surface);
        app.presentation.incumbent = Some(old_surface);
        let product = offered_explore();
        let read = crate::presentation_surface::test_sample_read(old);
        app.model
            .peer_disconnected(UiError::presentation("control gone"));
        let withdrawal = Withdrawal {
            instance: 1,
            source: old.content_session,
            through: old.content_sequence,
        };
        let other_session = crate::generated::presentation_source_session(
            crate::generated::PresentationSourceKind::Validation,
        );
        assert!(!withdrawal.matches(FrameReady {
            content_session: other_session,
            ..old
        }));
        drop(app.on_presentation(Message::Surface(Notification::Withdrawn(withdrawal))));
        assert!(app.presentation.surface().is_none());
        assert!(app.model.selected_detail_source().is_none());
        assert!(test_releases().is_empty());
        drop(read);
        assert_eq!(test_releases(), [old]);
        let mut next = product;
        next.frame.revision += 1;
        let next_frame = offer_explore(&next, old.presentation_revision + 1)
            .frame
            .unwrap();
        drop(app.on_presentation(Message::Surface(Notification::Native(next_frame))));
        drop(app.on_presentation(Message::Surface(Notification::Withdrawn(withdrawal))));
        assert_eq!(
            app.presentation.surface().and_then(|surface| surface.frame),
            Some(next_frame)
        );
        // An FD message already dequeued by Iced, and an independent locally
        // accepted offer, both lose admission at the same physical Drop.
        let queued = FrameReady {
            presentation_revision: next_frame.presentation_revision + 1,
            slot: 1 - next_frame.slot,
            ..next_frame
        };
        install_next(&app, queued);
        let unrelated = FrameReady {
            low: queued.low + 1,
            ..queued
        };
        install_next(&app, unrelated);
        drop(
            app.on_presentation(Message::Surface(Notification::ArenaRetiring((
                next_frame.high,
                next_frame.low,
            )))),
        );
        assert!(
            app.presentation
                .surface()
                .and_then(|surface| surface.frame)
                .is_none()
        );
        assert!(crate::presentation_surface::metadata::surface(queued).is_none());
        assert!(crate::presentation_surface::metadata::surface(unrelated).is_some());
        drop(app.on_presentation(Message::Surface(Notification::Native(queued))));
        drop(app.on_presentation(Message::Surface(Notification::Native(next_frame))));
        assert!(
            app.presentation
                .surface()
                .and_then(|surface| surface.frame)
                .is_none()
        );
        for released in [old, next_frame, queued] {
            assert_eq!(
                test_releases()
                    .iter()
                    .filter(|frame| **frame == released)
                    .count(),
                1
            );
        }
        drop(app.on_presentation(Message::Surface(Notification::Native(unrelated))));
        assert_eq!(
            app.presentation.surface().and_then(|surface| surface.frame),
            Some(unrelated)
        );
    }

    #[test]
    fn graphics_receipt_is_usable_without_control_or_domain_observations() {
        let (mut app, frame) = viewer_app();
        app.model.presentation = None;
        app.model.explore.snapshot = None;
        app.present_native_frame(frame);
        app.reconcile_surface_frame();
        assert_eq!(app.presentation.surface().unwrap().frame, Some(frame));
        assert!(test_releases().is_empty());
        app.presentation.discard();
        assert_eq!(test_releases(), vec![frame]);
    }

    #[test]
    fn replacement_receipts_preserve_encoder_custody_and_reject_stale_publications() {
        let (mut app, frame) = viewer_app();
        app.present_native_frame(frame);
        let capture = crate::presentation_surface::test_sample_read(frame);
        let next = FrameReady {
            low: frame.low + 1,
            presentation_revision: frame.presentation_revision + 1,
            ..frame
        };
        install_next(&app, next);
        app.present_native_frame(next);
        assert_eq!(app.presentation.surface().unwrap().frame, Some(next));
        assert!(test_releases().is_empty());
        app.present_native_frame(frame);
        assert_eq!(app.presentation.surface().unwrap().frame, Some(next));
        drop(capture);
        assert_eq!(test_releases(), vec![frame]);
        app.presentation.discard();
        assert_eq!(test_releases(), vec![frame, next]);
    }

    #[test]
    fn reconnect_preserves_capture_with_newer_or_missing_application_metadata() {
        for changed in [false, true] {
            let (mut app, frame) = viewer_app();
            app.present_native_frame(frame);
            let capture = crate::presentation_surface::test_sample_read(frame);
            let mut restored = app.model.explore.snapshot.clone();
            app.retire_peer(UiError::transport("capture continuity"));
            assert_eq!(app.presentation.surface().unwrap().frame, Some(frame));
            if changed {
                restored.as_mut().unwrap().revision += 10;
            }
            app.model.explore.snapshot = restored;
            app.model.presentation = None;
            app.model.set_foreground_feature(FeatureId::Explore);
            app.reconcile_surface_frame();
            assert_eq!(app.presentation.surface().unwrap().frame, Some(frame));
            assert!(test_releases().is_empty());
            app.presentation.discard();
            assert!(test_releases().is_empty());
            drop(capture);
            assert_eq!(test_releases(), vec![frame]);
        }
    }

    #[test]
    fn domain_control_publication_and_copy_reconcile_in_every_notification_order() {
        for [
            domain_position,
            control_position,
            physical_position,
            copy_position,
        ] in crate::view_model::test_support::presentation_arrival_orders()
        {
            let (mut app, frame) = viewer_app();
            navigate(&mut app, FeatureId::Validate);
            navigate(&mut app, FeatureId::Explore);
            assert_eq!(
                app.model.foreground_visual(),
                Some(PresentationSourceKind::Explore)
            );
            let next = FrameReady {
                content_sequence: 2,
                presentation_revision: 6,
                ..frame
            };
            install_next(&app, next);
            for position in 0..4 {
                if position == domain_position {
                    let explore = app.model.explore.snapshot.as_mut().unwrap();
                    explore.revision += 20;
                    app.reconcile_surface_frame();
                } else if position == control_position {
                    app.model.presentation = None;
                    app.reconcile_surface_frame();
                } else if position == physical_position {
                    app.present_native_frame(next);
                } else {
                    assert_eq!(position, copy_position);
                    drop(app.on_presentation(Message::Surface(
                        crate::presentation_surface::Notification::Copied(next),
                    )));
                }
                assert_eq!(
                    app.presentation.surface().unwrap().frame,
                    (position >= physical_position).then_some(next)
                );
                assert!(test_releases().is_empty());
            }
            app.presentation.discard();
            assert_eq!(test_releases(), vec![next]);
        }
    }

    #[test]
    fn rejected_graphics_receipt_preserves_retained_fallback_and_actual_readers() {
        let (mut app, frame) = viewer_app();
        app.present_native_frame(frame);
        let retained = app.presentation.surface().unwrap();
        app.presentation.retained = Some(retained);
        let retained_read = crate::presentation_surface::test_sample_read(frame);
        let next = FrameReady {
            presentation_revision: 6,
            content_sequence: 2,
            slot: 1,
            ..frame
        };
        install_next(&app, next);
        app.present_native_frame(next);
        let read = crate::presentation_surface::test_sample_read(next);
        drop(app.on_presentation(Message::Surface(
            crate::presentation_surface::Notification::SampleRejected(next),
        )));
        assert_eq!(app.presentation.retained, Some(retained));
        assert!(app.presentation.pending.is_none());
        assert!(test_releases().is_empty());
        drop(read);
        assert_eq!(test_releases(), vec![next]);
        app.presentation.discard();
        drop(retained_read);
        assert_eq!(test_releases(), vec![next, frame]);
    }

    #[test]
    fn application_writer_failure_does_not_revoke_a_completed_graphics_receipt() {
        let (mut app, frame) = viewer_app();
        app.present_native_frame(frame);
        let mut snapshot = app.model.presentation.clone().unwrap();
        snapshot.revision += 1;
        app.reduce_event(SystemEvent {
            state_revision: 0,
            delivery: crate::generated::EventDelivery::Critical,
            event: crate::generated::ApplicationEvent::PresentationPresentationFailed(
                crate::generated::PresentationFailed {
                    snapshot,
                    detail: "writer stopped".into(),
                },
            ),
        });
        assert_eq!(app.presentation.surface().unwrap().frame, Some(frame));
        assert!(!app.model.notices.is_empty());
        assert!(test_releases().is_empty());
        app.presentation.discard();
        assert_eq!(test_releases(), vec![frame]);
    }

    #[test]
    fn page_departure_retires_while_image_navigation_and_transport_preserve_frames() {
        for operation in 0..7 {
            let (mut app, frame) = viewer_app();
            let pending = FrameReady {
                presentation_revision: 6,
                ..frame
            };
            install_next(&app, pending);
            app.present_native_frame(pending);
            match operation {
                0 => {
                    navigate(&mut app, FeatureId::Train);
                }
                1 => {
                    drop(app.on_explore(crate::view::explore::Outcome::CloseDetailRequested));
                }
                2 => app.retire_peer(UiError::transport("peer closed")),
                3 => {
                    let (sender, _receiver) = Connection::test_channel();
                    drop(app.on_transport(TransportEvent::Connected(sender)));
                }
                4 => {
                    drop(app.on_explore(crate::view::explore::Outcome::NextRequested));
                }
                5 => {
                    drop(app.on_explore(crate::view::explore::Outcome::PreviousRequested));
                }
                _ => {
                    drop(app.on_explore(crate::view::explore::Outcome::ImageSelected(1)));
                }
            }
            if operation == 0 {
                assert_eq!(test_releases(), vec![pending]);
                assert!(
                    app.presentation
                        .surface()
                        .is_none_or(|surface| surface.frame.is_none())
                );
            } else {
                assert!(test_releases().is_empty());
                assert_eq!(app.presentation.surface().unwrap().frame, Some(pending));
            }
            app.presentation.discard();
            assert_eq!(test_releases(), vec![pending]);
        }
    }

    fn navigate(app: &mut App, feature: FeatureId) {
        drop(crate::app::update(
            app,
            crate::message::Message::Workspace(crate::view::router::Message::Navigation(
                crate::view::navigation::Message::PageSelected(feature),
            )),
        ));
    }

    fn assert_viewer_departed(app: &App) {
        assert_eq!(app.workspace.active(), FeatureId::Train);
        assert!(app.presentation.viewer.is_none());
        assert!(app.model.requested_upscale.is_none());
        assert!(app.model.sent_upscale.is_none());
        assert!(app.model.foreground_visual().is_none());
    }

    fn settle_upscale_stop(app: &mut App, correlation: u64) {
        app.reduce_reply(IntentReply {
            correlation,
            result: Ok(crate::application_codec::IntoApplicationValue::into_application_transport_value(())),
        });
    }

    #[test]
    fn mapped_navigation_preserves_current_viewer_and_dispatches_departure_and_reentry() {
        for persist in [false, true] {
            let (mut app, frame) = viewer_app();
            app.model
                .settings_snapshot
                .as_mut()
                .unwrap()
                .settingsstate
                .currentview = FeatureId::Explore;
            if persist {
                app.settings
                    .install(app.model.settings_snapshot.as_ref().unwrap());
            }
            app.reconcile_viewer();
            let mut requested = app.model.requested_upscale.clone().unwrap();
            requested.kernel = crate::generated::UpscaleKernel::ShiftLut;
            app.model.request_upscale(requested.clone());
            let viewer = app.presentation.viewer;
            app.present_native_frame(frame);
            record_draw(&app, frame, [0, 0, 640, 480]);
            let image = offered_explore();
            crate::presentation_surface::release(frame);
            let retained = crate::presentation_surface::drawn_detail();
            let pending = FrameReady {
                presentation_revision: 6,
                slot: 1,
                ..frame
            };
            crate::presentation_surface::metadata::install_explore(pending, &image);
            app.present_native_frame(pending);
            let (sender, mut receiver) = Connection::test_channel();
            app.connection = Some(sender);

            navigate(&mut app, FeatureId::Explore);
            assert_eq!(app.presentation.viewer, viewer);
            assert_eq!(app.model.requested_upscale.as_ref(), Some(&requested));
            assert!(app.model.sent_upscale.is_none());
            assert_eq!(app.presentation.surface().unwrap().frame, Some(pending));
            assert_eq!(crate::presentation_surface::drawn_detail(), retained);
            assert!(receiver.try_recv().is_err());
            assert_eq!(test_releases(), vec![frame]);

            navigate(&mut app, FeatureId::Train);
            assert_viewer_departed(&app);
            assert_eq!(test_releases(), vec![frame, pending]);
            let crate::transport_connection::CapturedRecord::Intent(stop) = receiver
                .try_recv()
                .expect("expected mapped navigation Stop")
            else {
                panic!("expected Stop intent");
            };
            assert_eq!(
                stop,
                crate::generated::encode_upscale_Stop(stop.correlation).record
            );
            if persist {
                let crate::transport_connection::CapturedRecord::Intent(settings) = receiver
                    .try_recv()
                    .expect("expected persisted page selection")
                else {
                    panic!("expected Settings intent");
                };
                assert_eq!(
                    settings.endpoint_id,
                    crate::generated::application_intent_endpoint_stable_id(
                        ApplicationIntentEndpoint::SettingsUpdate,
                    )
                );
                assert_eq!(app.settings.draft().unwrap().currentview, FeatureId::Train);
            }
            assert!(receiver.try_recv().is_err());

            settle_upscale_stop(&mut app, stop.correlation);
            assert!(receiver.try_recv().is_err());
            // The returned source starts Basic after its new physical
            // publication is drawn, without a Settings or Presentation event.
            navigate(&mut app, FeatureId::Explore);
            let returned = offer_explore(&image, 7);
            app.present_native_frame(returned.frame.unwrap());
            draw_surface(returned);
            drop(app.on_presentation(Message::Surface(
                crate::presentation_surface::Notification::Drawn,
            )));
            let basic = app.model.requested_upscale.clone().unwrap();
            assert_eq!(basic.kernel, crate::generated::UpscaleKernel::Default);
            assert_eq!(basic.source, requested.source);
            assert_eq!(basic.document, requested.document);
            assert_eq!(app.presentation.viewer, viewer);
            assert_eq!(app.model.sent_upscale.as_ref(), Some(&basic));
            navigate(&mut app, FeatureId::Explore);
            assert_presentation_selection(&mut receiver, basic.source.source.clone());
            let crate::transport_connection::CapturedRecord::Intent(intent) =
                receiver.try_recv().unwrap()
            else {
                panic!("expected automatic Basic");
            };
            assert_eq!(
                intent,
                crate::generated::encode_upscale_Start(intent.correlation, basic).record
            );
            assert!(receiver.try_recv().is_err());
            assert_eq!(test_releases(), vec![frame, pending]);
        }
    }

    #[test]
    fn annotation_page_open_and_viewer_copy_have_distinct_source_contracts() {
        let (mut app, frame) = viewer_app();
        crate::presentation_surface::clear_drawn_detail();
        let before = app.model.annotation.snapshot.clone();
        let (sender, _receiver) = Connection::test_channel();
        app.connection = Some(sender);
        assert!(!app.copy_viewer_to_annotation());
        assert_eq!(app.model.annotation.snapshot, before);
        app.workspace.select(FeatureId::Annotate);
        app.model.set_foreground_feature(FeatureId::Annotate);
        assert!(app.open_annotation());
        assert_eq!(app.model.annotation.snapshot, before);
        drop(app);

        let (mut app, _) = viewer_app();
        let (sender, _receiver) = Connection::test_channel();
        app.connection = Some(sender);
        app.presentation.pending = Some(Surface {
            frame: Some(frame),
            ..app.presentation.surface.unwrap()
        });
        record_draw(&app, frame, [0, 0, 640, 480]);
        assert!(app.copy_viewer_to_annotation());
    }

    #[test]
    fn annotation_copy_admits_busy_work_and_rejects_unavailable_or_stale_sources() {
        for condition in 0..5 {
            let (mut app, frame) = viewer_app();
            app.model
                .annotation
                .snapshot
                .as_mut()
                .unwrap()
                .inputdocumentepoch = 31;
            app.integration = Some(crate::integration_control::Controller::new(
                true,
                false,
                String::new(),
                String::new(),
                String::new(),
                "copy".into(),
            ));
            let (sender, mut receiver) = Connection::test_channel();
            app.connection = Some(sender);
            let before = app.model.annotation.snapshot.clone();
            record_draw(&app, frame, [0, 0, 640, 480]);
            let drawn_source = crate::presentation_surface::viewer_annotation_request().unwrap();
            match condition {
                0 => app.model.annotation.snapshot = None,
                1 => app.model.annotation.snapshot.as_mut().unwrap().busy = true,
                2 => crate::presentation_surface::metadata::retire(frame),
                3 => record_draw(&app, frame, [1, 0, 640, 480]),
                _ => crate::presentation_surface::clear_drawn_detail(),
            }
            let at_request = app.model.annotation.snapshot.clone();
            if condition == 1 {
                assert!(app.copy_viewer_to_annotation());
                assert_eq!(
                    app.integration.as_ref().unwrap().annotation_open_for_test(),
                    Some((
                        &drawn_source,
                        at_request.as_ref().unwrap().inputdocumentepoch
                    ))
                );
                let crate::transport_connection::CapturedRecord::Intent(open) = receiver
                    .try_recv()
                    .expect("expected queued Annotation Open")
                else {
                    panic!("expected Annotation intent");
                };
                assert_eq!(
                    open,
                    crate::generated::encode_annotation_Open(open.correlation, drawn_source).record
                );
                assert_eq!(app.model.pending_count(), 1);
                assert!(
                    app.model
                        .has_pending(ApplicationIntentEndpoint::AnnotationOpen)
                );
            } else {
                assert!(!app.copy_viewer_to_annotation());
                assert_eq!(
                    app.integration.as_ref().unwrap().annotation_open_for_test(),
                    None
                );
                assert_eq!(app.model.pending_count(), 0);
            }
            assert!(receiver.try_recv().is_err());
            assert_eq!(app.model.annotation.snapshot, at_request);
            if condition >= 2 {
                assert_eq!(app.model.annotation.snapshot, before);
            }
        }
    }

    #[test]
    fn viewer_copy_ignores_unrelated_logical_sources_and_encodes_the_drawn_frame() {
        for condition in 0..5 {
            let (mut app, frame) = viewer_app();
            let expected = offered_explore().frame;
            record_draw(&app, frame, [0, 0, 640, 480]);
            let (sender, mut receiver) = Connection::test_channel();
            app.connection = Some(sender);
            match condition {
                0 => app.model.explore.snapshot = None,
                1 => app.model.explore.snapshot.as_mut().unwrap().mode = ExploreMode::Gallery,
                2 => app.model.explore.snapshot.as_mut().unwrap().selectedimage = None,
                3 => {
                    app.model
                        .explore
                        .snapshot
                        .as_mut()
                        .unwrap()
                        .detail
                        .showoriginaldimensions = true
                }
                _ => app.model.presentation = None,
            }
            if condition <= 2 {
                assert!(!app.open_annotation());
            }
            assert!(app.copy_viewer_to_annotation());
            let crate::transport_connection::CapturedRecord::Intent(intent) =
                receiver.try_recv().unwrap()
            else {
                panic!("expected exact Annotation Open");
            };
            assert_eq!(
                intent,
                crate::generated::encode_annotation_Open(
                    intent.correlation,
                    AnnotationOpen {
                        crop: crate::generated::VisualRegion {
                            x: 0,
                            y: 0,
                            width: expected.extent.width,
                            height: expected.extent.height
                        },
                        target: expected.extent.clone(),
                        source: expected,
                    }
                )
                .record
            );
        }
    }

    #[test]
    fn viewer_copy_classifies_the_drawn_crop_and_exact_retained_upscale() {
        let (mut app, mut frame) = viewer_app();
        let explore = app.model.explore.snapshot.as_mut().unwrap();
        explore.detail.showoriginaldimensions = false;
        let mut source = offered_explore();
        source.frame.content = crate::generated::VisualRegion {
            x: 10,
            y: 20,
            width: 500,
            height: 300,
        };
        let input = source.frame.clone();
        let upscale = app.model.upscale_snapshot.as_mut().unwrap();
        upscale.ready = true;
        upscale.busy = false;
        let request = crate::generated::UpscaleRequest {
            source: input,
            kernel: upscale.kernel,
            document: source.document.clone(),
        };
        let derived = upscale_image(&request, 2);
        let expected = derived.frame.clone();
        app.model.requested_upscale = Some(request.clone());
        upscale.methods[0].available = true;
        upscale.methods[0].completed = Some(request);
        app.model
            .set_foreground_visual(Some(PresentationSourceKind::Upscale));
        frame.content_session = 5;
        frame.content_sequence = expected.revision;
        frame.content_width = expected.extent.width;
        frame.content_height = expected.extent.height;
        use crate::presentation_surface::metadata;
        let bytes = metadata::encode(
            expected.clone(),
            metadata::encode_product(crate::generated::ApplicationSystem::Upscale, derived),
            Some(metadata::encode_product(
                crate::generated::ApplicationSystem::Explore,
                source,
            )),
        );
        metadata::install(
            frame,
            frame.content_width,
            frame.content_height,
            frame.presentation_revision,
            &bytes,
        )
        .unwrap();
        app.presentation.surface.as_mut().unwrap().width = frame.content_width;
        app.presentation.surface.as_mut().unwrap().height = frame.content_height;
        app.presentation.pending = Some(Surface {
            frame: Some(frame),
            ..app.presentation.surface.unwrap()
        });
        let (sender, mut receiver) = Connection::test_channel();
        app.connection = Some(sender);
        // The captured Explore preference is deliberately the opposite of this draw.
        app.model
            .explore
            .snapshot
            .as_mut()
            .unwrap()
            .detail
            .showoriginaldimensions = true;
        app.model.explore.snapshot.as_mut().unwrap().revision += 100;
        record_draw(&app, frame, [40, 80, 2000, 1200]);
        assert!(app.copy_viewer_to_annotation());
        let crate::transport_connection::CapturedRecord::Intent(intent) =
            receiver.try_recv().unwrap()
        else {
            panic!("expected Annotation Open");
        };
        let encoded = crate::generated::encode_annotation_Open(
            intent.correlation,
            AnnotationOpen {
                crop: expected.content.clone(),
                target: crate::generated::VisualExtent {
                    width: 1600,
                    height: 1200,
                },
                source: expected,
            },
        );
        assert_eq!(intent, encoded.record);
    }
}
