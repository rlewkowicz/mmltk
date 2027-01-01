use crate::fluent_theme::Element;
use crate::presentation_surface::Surface;
use crate::view_model::ApplicationModel;

/// Binds drawing input and review gestures to the displayed image.
mod canvas;
/// Projects class and geometry controls for the current selection.
mod properties;
/// Coordinates training sample review, previews and save confirmation.
mod review;
/// Presents profile and output settings for annotation sessions.
mod setup;
/// Presents class, geometry and tool drafts for the active selection.
pub(crate) mod sidebar;
/// Selects frames from the document’s navigation strip.
mod timeline;
/// Presents drawing tools and their keyboard equivalents.
mod toolbar;

/// Identifies the annotation surface for workspace inspection.
pub const WORKSPACE_ID: &str = "annotation.workspace.surface";
/// Locates the editor’s scrolling control panel.
pub const SIDEBAR_ID: &str = "annotation.sidebar";
/// Targets the category list independently of object navigation.
pub(crate) const CLASS_LIST_ID: &str = "annotation.classes.list";
/// Cap the scrolling list height at the Studio layout limit.
pub(crate) use crate::studio::ANNOTATION_LIST_HEIGHT as LIST_MAX_HEIGHT;
/// Locates the scene object list for scrolling and inspection.
pub(crate) const OBJECT_LIST_ID: &str = "annotation.objects.list";
/// Targets the frame strip within the annotation workspace.
pub const TIMELINE_ID: &str = "annotation.timeline";

pub(crate) use properties::AnnotationProperties;
pub(crate) use review::AnnotationReview;
pub(crate) use setup::AnnotationSetup;
pub(crate) use timeline::AnnotationTimeline;
pub(crate) use toolbar::{AnnotationToolbar, tool_id};

/// Keyboard command subject to canvas ownership and widget focus.
#[derive(Debug, Clone)]
pub enum Shortcut {
    /// Activate the drawing tool matching the pressed letter.
    Tool(
        /// Tool resolved from the generated choices.
        crate::generated::AnnotationTool,
    ),
    /// Revert the most recent reversible document change.
    Undo,
    /// Reapply an edit previously undone.
    Redo,
    /// Write the current document to its configured destination.
    Save,
    /// Remove the selected object from the scene.
    Delete,
    /// Abandon the active canvas gesture.
    Cancel,
    /// Refit the image within the available canvas.
    Fit,
}

/// Operation on a retained training sample requiring application dispatch.
#[derive(Debug, Clone)]
pub enum ReviewAction {
    /// Request refinement of the reviewed image.
    Refine(
        /// Source selection and parameters for the refinement.
        crate::generated::AnnotationRefineRequest,
    ),
    /// Submit image assistance for the selected review target.
    Assist(
        /// Preview or edit request bound to the reviewed source.
        crate::generated::AnnotationAssistRequest,
    ),
    /// Inspect a candidate in the retained result.
    Inspect(
        /// Candidate identity scoped to the current review.
        crate::generated::AnnotationCandidateRequest,
    ),
    /// Request saving the specified reviewed sample.
    Save(
        /// Review identity to validate before saving.
        crate::generated::AnnotationReviewTarget,
    ),
    /// Commit a training save after confirmation.
    Confirm(
        /// Confirmed sample and save choices sent to the application.
        crate::generated::AnnotationTrainingSave,
    ),
}

/// Input routed to the annotation editor or its child controls.
#[derive(Debug, Clone)]
pub enum Message {
    /// Update local assistance controls for the current snapshot.
    AssistEdit(
        /// Change emitted by the shared image assistance panel.
        crate::view::shared::image_assist::Message,
    ),
    /// Route a gesture against the frame actually drawn.
    AssistGesture(
        /// Visual identity used to reject stale pointer input.
        crate::generated::VisualFrame,
        /// Pointer movement or button transition in the displayed workspace.
        crate::presentation_surface::SurfaceGesture,
    ),
    /// Navigate back to the live capture workspace.
    ReturnLive,
    /// Cancel assistance against the current reviewed snapshot.
    CancelAssist,
    /// Retry the pending assistance request when possible.
    RetryAssist,
    /// Route an operation on the reviewed training sample.
    Review(
        /// Action to dispatch directly or enqueue for preview.
        ReviewAction,
    ),
    /// Request keyboard handling if the canvas owns input.
    Shortcut(
        /// Command awaiting a widget focus check.
        Shortcut,
    ),
    /// Resume a shortcut after the application queries focus.
    ShortcutResolved {
        /// Original command retained while focus was queried.
        shortcut: Shortcut,
        /// Suppress keyboard handling while the brush input has focus.
        focused: bool,
        /// Interaction version used by the application to reject a stale response.
        interaction_revision: u64,
    },
    /// Release keyboard ownership when a text field gains focus.
    TextFocused,
    /// Ask to import an available image for annotation.
    OpenRequested,
    /// Request persistence of the open annotation document.
    SaveRequested,
    /// Read a document from the configured output location.
    LoadRequested,
    /// Cancel drawing without stopping the annotation worker.
    CancelRequested,
    /// Advance the local fit revision to reset the viewport.
    FitRequested,
    /// Browse a path for an installed settings field.
    DialogRequested(
        /// Stable reflected identity of the picker destination.
        u64,
    ),
    /// Stage an immediate change to the annotation learning profile.
    LearningProfile(
        /// Profile key selected in the setup controls.
        String,
    ),
    /// Edit the output path using delayed settings submission.
    OutputDirectoryChanged(
        /// Proposed directory text retained in the settings draft.
        String,
    ),
    /// Forward a tool or property change to the inspector.
    Sidebar(
        /// Inspector input resolved against the current annotation model.
        sidebar::Message,
    ),
    /// Route a navigation change from the frame strip.
    Timeline(
        /// Timeline command carrying the intended document change.
        timeline::Message,
    ),
}

/// Application work remaining after local annotation input handling.
#[derive(Debug, Clone)]
pub enum Outcome {
    /// Switch back to Live without submitting an edit.
    ReturnLive,
    /// Drain the next eligible image assistance request.
    PreviewQueued,
    /// Submit the selected training review operation.
    Review(
        /// Review intent with its original target preserved.
        ReviewAction,
    ),
    /// Ask the application to check widget focus before executing.
    ShortcutRequested(
        /// Pending command to return with the focus result.
        Shortcut,
    ),
    /// Open an image through the application’s import policy.
    OpenRequested,
    /// Save to the installed output path once settings settle.
    SaveRequested,
    /// Load from the installed directory when annotation is available.
    LoadRequested,
    /// Stop active annotation work if cancellation is still available.
    StopRequested,
    /// Open the application picker for a settings destination.
    DialogRequested(
        /// Declaration key used to resolve native picker policy.
        u64,
    ),
    /// Submit an edit when the current workspace admits changes.
    EditRequested(
        /// Typed request prepared from the inspector or frame strip.
        crate::generated::AnnotationEditRequest,
    ),
    /// Schedule persistence of an annotation settings draft.
    SettingsEdited(
        /// Submission timing chosen for the edited control.
        crate::view::settings::EditSchedule,
    ),
}

/// Retains annotation interaction state between workspace redraws.
#[derive(Default)]
pub struct Component {
    /// Preserves the editor’s scroll position across layout changes.
    scroll: crate::view::workflow::EditorScroll,
    /// Tracks training review drafts and outstanding assistance requests.
    review: review::Editor,
    /// Holds property drafts associated with the selected shape.
    sidebar: sidebar::Component,
    /// Maintains input routing to the displayed document.
    canvas: canvas::Component,
    /// Retains navigation state for the frame strip.
    timeline: timeline::Component,
    /// Wrapping offset added to the surface’s fit revision.
    fit_revision: u64,
    /// Shared flag granting keyboard commands to the drawing surface.
    keyboard_canvas: std::sync::Arc<std::sync::atomic::AtomicBool>,
}

impl Component {
    /// Install or detach the transport used for drawing input.
    pub fn set_connection(&self, connection: Option<crate::transport_connection::Connection>) {
        self.canvas.set_connection(connection);
    }
    /// Refresh property drafts and synchronize review state when a snapshot exists.
    pub fn rebase(&mut self, model: &ApplicationModel) {
        self.sidebar.rebase(&model.annotation);
        if let Some(s) = &model.annotation.snapshot {
            self.review.sync(s);
        }
    }

    /// Take the next assistance request eligible for the installed snapshot.
    pub(crate) fn next_assist(
        &mut self,
        model: &ApplicationModel,
    ) -> Option<crate::generated::AnnotationAssistRequest> {
        self.review.next(model.annotation.snapshot.as_ref()?)
    }
    /// Record the submitted correlation or unsuccessful dispatch.
    pub(crate) fn assist_sent(&mut self, id: Option<u64>) {
        self.review.submitted(id);
    }
    /// Match a reply to its submission and optional admission number.
    pub(crate) fn assist_reply(&mut self, id: u64, admission: Option<u64>) {
        self.review.reply(id, admission);
    }
    /// Preserve interrupted assistance work and release the active review gesture on disconnect.
    pub(crate) fn assist_disconnected(&mut self) {
        self.review.disconnect();
    }

    /// Apply local input and return optional application work or an edit error.
    pub fn update(
        &mut self,
        application: &mut ApplicationModel,
        settings: &mut crate::view::settings::SettingsModel,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        if matches!(
            &message,
            Message::OutputDirectoryChanged(_)
                | Message::LearningProfile(_)
                | Message::Sidebar(_)
                | Message::DialogRequested(_)
        ) {
            self.keyboard_canvas
                .store(false, std::sync::atomic::Ordering::Relaxed);
        }
        let outcome = match message {
            Message::ReturnLive => Outcome::ReturnLive,
            Message::CancelAssist => {
                let Some(s) = &application.annotation.snapshot else {
                    return Ok(None);
                };
                return Ok(self.review.cancel(s));
            }
            Message::RetryAssist => return Ok(self.review.retry()),
            Message::AssistEdit(edit) => {
                let Some(s) = &application.annotation.snapshot else {
                    return Ok(None);
                };
                if matches!(
                    &edit,
                    crate::view::shared::image_assist::Message::ClickTool(_)
                ) {
                    self.canvas.cancel();
                }
                return Ok(self.review.edit(s, edit));
            }
            Message::AssistGesture(frame, g) => {
                let Some(s) = &application.annotation.snapshot else {
                    return Ok(None);
                };
                return Ok(self.review.gesture(s, &frame, g));
            }
            Message::TextFocused => {
                self.keyboard_canvas
                    .store(false, std::sync::atomic::Ordering::Relaxed);
                return Ok(None);
            }
            Message::Shortcut(shortcut) => {
                return Ok(self
                    .keyboard_canvas
                    .load(std::sync::atomic::Ordering::Relaxed)
                    .then_some(Outcome::ShortcutRequested(shortcut)));
            }
            Message::ShortcutResolved {
                shortcut, focused, ..
            } => {
                if focused {
                    return Ok(None);
                }
                if !self
                    .keyboard_canvas
                    .load(std::sync::atomic::Ordering::Relaxed)
                {
                    return Ok(None);
                }
                let command = match shortcut {
                    Shortcut::Tool(tool) => Message::Sidebar(sidebar::Message::ToolSelected(tool)),
                    Shortcut::Undo => Message::Sidebar(sidebar::Message::UndoRequested),
                    Shortcut::Redo => Message::Sidebar(sidebar::Message::RedoRequested),
                    Shortcut::Save => Message::SaveRequested,
                    Shortcut::Delete => Message::Sidebar(sidebar::Message::Sidebar(
                        crate::generated::AnnotationSidebarCommand::Delete,
                    )),
                    Shortcut::Cancel => Message::CancelRequested,
                    Shortcut::Fit => Message::FitRequested,
                };
                let result = self.update(application, settings, command);
                self.keyboard_canvas
                    .store(true, std::sync::atomic::Ordering::Relaxed);
                return result;
            }
            Message::FitRequested => {
                self.fit_revision = self.fit_revision.wrapping_add(1);
                return Ok(None);
            }
            Message::CancelRequested => {
                self.canvas.cancel();
                return Ok(None);
            }
            Message::Review(ReviewAction::Assist(r)) => {
                let Some(s) = &application.annotation.snapshot else {
                    return Ok(None);
                };
                return Ok(self.review.enqueue(s, r));
            }
            Message::Review(action) => Outcome::Review(action),
            Message::OpenRequested => Outcome::OpenRequested,
            Message::SaveRequested => Outcome::SaveRequested,
            Message::LoadRequested => Outcome::LoadRequested,
            Message::DialogRequested(id) => Outcome::DialogRequested(id),
            Message::LearningProfile(profile) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                    crate::generated::edit_workflowsannotatelearningprofile(draft, profile)
                })?,
            ),
            Message::OutputDirectoryChanged(value) => Outcome::SettingsEdited(
                settings.edit(crate::view::settings::EditCadence::Debounced, |draft| {
                    crate::generated::edit_workflowsannotateoutputdir(draft, value)
                })?,
            ),
            Message::Sidebar(message) => {
                if matches!(&message, sidebar::Message::ToolSelected(_)) {
                    self.review.release_pointer();
                }
                let Some(outcome) = self.sidebar.update(&application.annotation, message)? else {
                    return Ok(None);
                };
                match outcome {
                    sidebar::Outcome::EditRequested(mut request) => {
                        if let crate::generated::AnnotationEdit::AnnotationMaskCleanupEdit(edit) =
                            &mut request.edit
                        {
                            edit.radius = settings.draft.as_ref().map_or_else(
                                || crate::generated::default_uimaskcleanupradius().unwrap(),
                                |draft| draft.ui.maskcleanupradius,
                            ) as u16;
                        }
                        Outcome::EditRequested(request)
                    }
                    sidebar::Outcome::BrushRadiusChanged(value) => Outcome::SettingsEdited(
                        settings.edit(crate::view::settings::EditCadence::Immediate, |draft| {
                            crate::generated::edit_uiannotationbrushradius(draft, value)
                        })?,
                    ),
                    sidebar::Outcome::StopRequested => Outcome::StopRequested,
                }
            }
            Message::Timeline(message) => match self.timeline.update(message) {
                timeline::Outcome::EditRequested(request) => Outcome::EditRequested(request),
            },
        };
        Ok(Some(outcome))
    }

    // CLEANUP-IGNORE: Annotation owns a pointer-aware component entry point.
    /// Borrow the model and settings to build the editor around an optional image.
    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a crate::view::settings::SettingsModel,
        surface: Option<Surface>,
        width: f32,
    ) -> Element<'a, Message> {
        let surface = surface.map(|mut surface| {
            surface.fit_revision = surface.fit_revision.wrapping_add(self.fit_revision);
            surface
        });
        let settings_edit_available = settings.draft.is_some() && model.settings_edit_available();
        let settings_settled = !settings.has_local_edits();
        let setup = setup::view(model, settings, settings_edit_available, settings_settled);
        let assist_selected = model.annotation.snapshot.as_ref().is_some_and(|s| {
            s.trainingsource.is_some()
                && self.review.tool != crate::view::shared::image_assist::ClickTool::Navigate
        });
        let review_frame = assist_selected
            .then(|| crate::presentation_surface::drawn_annotation(None))
            .flatten();
        let workspace: Element<'a, Message> = canvas::view(
            surface,
            self.canvas.binding(
                settings.draft.as_ref().map_or_else(
                    || crate::generated::default_uiannotationbrushradius().unwrap(),
                    |draft| draft.ui.annotationbrushradius,
                ) as u16,
                assist_selected,
            ),
            review_frame,
            self.keyboard_canvas.clone(),
            crate::workspace_fps::enabled(settings),
            surface.is_some_and(|surface| surface.frame.is_some())
                && model.annotation.snapshot.as_ref().is_some_and(|s| s.busy),
        );
        let advanced = self
            .timeline
            .view(&model.annotation, model.annotation_edit_available())
            .map(Message::Timeline);
        let diagnostics = properties::view(
            &self.sidebar,
            &model.annotation,
            model.annotation_edit_available(),
            model.annotation_stop_available(),
        )
        .map(Message::Sidebar);
        let image = crate::studio::annotation_image::view(
            toolbar::actions(
                &model.annotation,
                settings,
                model.annotation_edit_available(),
                settings_edit_available,
            ),
            crate::view::image_viewer::fitted(surface, workspace),
        );
        let review = self.review.view(model);
        let inspector =
            crate::studio::annotation_inspector::view(review.is_some(), diagnostics, review);
        crate::view::workflow::Regions::new(
            crate::generated::FeatureId::Annotate,
            setup,
            image,
            advanced,
            inspector,
            crate::view::workflow::primary_action(
                crate::generated::FeatureId::Annotate,
                model.primary_action_active(crate::generated::FeatureId::Annotate),
                (settings_settled && model.annotation_save_available())
                    .then_some(Message::SaveRequested),
                None,
            ),
            &self.scroll,
        )
        .render(width, settings.draft.as_ref())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::test_support::widgets::{pointer_event, renderer};
    use crate::view::shared::scroll::FindControl;
    use iced::advanced::{mouse, widget, widget::Operation};
    use iced_runtime::{UserInterface, core::input_method, user_interface::Cache};

    pub(super) struct Controls {
        renderer: iced::Renderer,
        cache: Cache,
        size: iced::Size,
    }

    impl Controls {
        pub(super) fn new(width: f32) -> Self {
            Self {
                renderer: renderer(),
                cache: Cache::new(),
                size: iced::Size::new(width, 4096.0),
            }
        }

        pub(super) fn inspect<M>(&self, view: Element<'_, M>) -> crate::gui_inspector::Snapshot {
            crate::gui_inspector::Snapshot::inspect(view, &self.renderer, self.size)
        }

        pub(super) fn click<M: std::fmt::Debug>(
            &mut self,
            view: Element<'_, M>,
            id: &str,
        ) -> Option<M> {
            let mut messages = self.input(view, id, None);
            assert!(
                messages.len() <= 1,
                "duplicate action at {id}: {messages:?}"
            );
            messages.pop()
        }

        pub(super) fn input<M>(
            &mut self,
            view: Element<'_, M>,
            id: &str,
            replace: Option<String>,
        ) -> Vec<M> {
            let mut ui = UserInterface::build(
                view,
                self.size,
                std::mem::take(&mut self.cache),
                &mut self.renderer,
            );
            let key = widget::Id::from(id.to_owned());
            let mut find = FindControl::new(key.clone());
            ui.operate(&self.renderer, &mut widget::operation::black_box(&mut find));
            let widget::operation::Outcome::Some(Some(bounds)) = find.finish() else {
                panic!("missing annotation control {id}")
            };
            let visible = bounds.visible().expect("visible annotation control");
            assert!(visible.width > 0.0 && visible.height > 0.0, "{id}");
            let position = visible.center();
            let cursor = mouse::Cursor::Available(position);
            let mut messages = Vec::new();
            let click = [true, false].map(|down| pointer_event(down, false, position));
            let commit =
                replace.map(|value| iced::Event::InputMethod(input_method::Event::Commit(value)));
            for event in click.into_iter().chain(commit) {
                if matches!(event, iced::Event::InputMethod(_)) {
                    ui.operate(
                        &self.renderer,
                        &mut widget::operation::text_input::select_all(key.clone()),
                    );
                }
                ui.update(
                    &iced::window::Headless,
                    &iced_runtime::core::shell::Waker::noop(),
                    &[(event, cursor)],
                    cursor,
                    &mut self.renderer,
                    &mut messages,
                );
            }
            self.cache = ui.into_cache();
            messages
        }
    }

    fn ready_model() -> ApplicationModel {
        let mut model = crate::view_model::test_support::bootstrapped();
        let annotation = model.annotation.snapshot.as_mut().unwrap();
        annotation.ready = true;
        annotation.busy = false;
        annotation.revision = 1;
        annotation.uirevision = 1;
        annotation.inputdocumentepoch = 1;
        annotation.ui.documentrevision = 1;
        crate::view_model::test_support::annotation_offer(annotation, 1);
        model
    }

    #[test]
    fn profile_buttons_submit_only_the_selected_catalog_and_leave_the_document_open() {
        use crate::generated::update_workflowsannotatelearningprofile;
        let mut model = ready_model();
        let mut settings = crate::view::settings::installed_settings_model();
        let mut controls = Controls::new(216.0);
        let mut component = Component::default();
        let initial = model.annotation.snapshot.clone();
        let message = controls
            .click(
                setup::view(&model, &settings, true, true),
                "annotate.profile.hud",
            )
            .unwrap();
        assert!(matches!(
            component.update(&mut model, &mut settings, message),
            Ok(Some(Outcome::SettingsEdited(
                crate::view::settings::EditSchedule::FlushNow
            )))
        ));
        let request = settings.take_request(Default::default()).unwrap();
        assert_eq!(
            request.updates,
            [update_workflowsannotatelearningprofile("hud".into())]
        );
        let rendered = controls.inspect(setup::view(&model, &settings, true, false));
        assert!(rendered.texts().any(|text| text.contains("health_bar")));
        assert_eq!(model.annotation.snapshot, initial);
    }

    #[test]
    fn ordinary_sidebar_and_keyboard_tools_reclaim_the_review_canvas() {
        use crate::generated::{AnnotationEdit, AnnotationTool, AssistSeedOperation};
        use crate::view::shared::image_assist::ClickTool;
        let mut model = ready_model();
        let mut settings = crate::view::settings::installed_settings_model();
        let mut ui = Component::default();
        for (previous, tool, keyboard) in [
            (
                ClickTool::Seed(AssistSeedOperation::Add),
                AnnotationTool::MaskPaint,
                false,
            ),
            (ClickTool::Pick, AnnotationTool::MaskErase, true),
        ] {
            ui.review.tool = previous;
            ui.keyboard_canvas
                .store(true, std::sync::atomic::Ordering::Relaxed);
            let msg = if keyboard {
                Message::ShortcutResolved {
                    shortcut: Shortcut::Tool(tool),
                    interaction_revision: 1,
                    focused: false,
                }
            } else {
                Message::Sidebar(sidebar::Message::ToolSelected(tool))
            };
            let Some(Outcome::EditRequested(request)) =
                ui.update(&mut model, &mut settings, msg).unwrap()
            else {
                panic!("ordinary tool edit missing")
            };
            assert!(
                matches!(request.edit,AnnotationEdit::AnnotationToolEdit(edit) if edit.tool==tool)
            );
            assert_eq!(ui.review.tool, ClickTool::Navigate);
        }
    }

    #[test]
    fn page_maps_sidebar_domain_outcomes_without_owning_raw_messages() {
        let mut model = ApplicationModel::default();
        let mut component = Component::default();
        let mut settings = crate::view::settings::SettingsModel::default();
        assert!(matches!(
            component
                .update(
                    &mut model,
                    &mut settings,
                    Message::Sidebar(sidebar::Message::UndoRequested),
                )
                .unwrap(),
            Some(Outcome::EditRequested(_))
        ));
    }

    #[test]
    fn absent_snapshot_rebase_resets_the_complete_inspector_projection() {
        let mut component = Component::default();
        component.sidebar.stage_component_reset_fixture();
        assert!(component.sidebar.has_component_reset_fixture());

        component.rebase(&ApplicationModel::default());
        assert!(component.sidebar.is_default_projection());

        let model = ready_model();
        component.rebase(&model);
        assert!(!component.sidebar.has_component_reset_fixture());
    }
}

/// Map uncaptured, nonrepeated key presses to canvas commands pending focus checks.
pub(crate) fn shortcuts() -> iced::Subscription<Message> {
    iced::event::listen_with(|event, status, _| {
        if status == iced::event::Status::Captured {
            return None;
        }
        let iced::Event::Keyboard(iced::keyboard::Event::KeyPressed {
            key,
            modifiers,
            repeat: false,
            ..
        }) = event
        else {
            return None;
        };
        use iced::keyboard::{Key, key::Named};
        if key == Key::Named(Named::Escape) {
            return Some(Message::Shortcut(Shortcut::Cancel));
        }
        if key == Key::Named(Named::Delete) {
            return Some(Message::Shortcut(Shortcut::Delete));
        }
        let Key::Character(key) = key else {
            return None;
        };
        let key = key.to_lowercase();
        if modifiers.control() {
            return match key.as_str() {
                "z" if modifiers.shift() => Some(Message::Shortcut(Shortcut::Redo)),
                "z" => Some(Message::Shortcut(Shortcut::Undo)),
                "s" => Some(Message::Shortcut(Shortcut::Save)),
                _ => None,
            };
        }
        if key == "f" {
            return Some(Message::Shortcut(Shortcut::Fit));
        }
        let mut chars = key.chars();
        let letter = chars.next()?.to_ascii_uppercase();
        if chars.next().is_some() {
            return None;
        }
        crate::generated::ANNOTATION_TOOL_VALUES
            .iter()
            .copied()
            .find(|tool| toolbar::shortcut(*tool).starts_with(letter))
            .map(|tool| Message::Shortcut(Shortcut::Tool(tool)))
    })
}
