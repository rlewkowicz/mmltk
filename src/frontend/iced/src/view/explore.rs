/// Projects searchable class selections for filters and overlays.
pub(crate) mod classes;
/// Edits data sources, loading choices and sample filters.
pub mod dataset;
/// Displays a selected image with navigation and scaling controls.
pub mod detail;
/// Combines sample information, overlay classes and export controls.
pub mod details;
/// Presents the scrollable contact sheet and featured image.
pub mod gallery;
/// Shares label and shape visibility controls across Explore surfaces.
pub mod overlay;
/// Reconciles pending edits, viewport demand and pointer selection.
pub mod state;

use super::workflow::PaneLayout;
use crate::fluent_theme::Element;
use crate::presentation_surface::Surface;
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view_model::{ApplicationModel, ExploreModel};

/// Identifies the pane containing dataset and filter controls.
pub const DATASET_PANE_ID: &str = "explore.pane.dataset_filters";
/// Targets the sample information and export pane.
pub const DETAILS_PANE_ID: &str = "explore.pane.dataset_details";
/// Locates the scrollable inside the dataset controls.
pub const DATASET_SCROLL_ID: &str = "explore.pane.dataset_filters.scroll";
#[cfg(test)]
pub const DETAILS_SCROLL_ID: &str = "explore.pane.dataset_details.scroll";
/// Targets admission of a selected compiled source.
pub const OPEN_ID: &str = "explore.open";
/// Locates cancellation of active Explore work.
pub const STOP_ID: &str = "explore.stop";
/// Identifies the card reporting dataset state.
pub const STATUS_CARD_ID: &str = "explore.card.status";
/// Locates the surface displaying the gallery atlas.
pub const GALLERY_WORKSPACE_ID: &str = "explore.gallery.workspace";
/// Targets feedback about gallery rendering capacity.
pub const GALLERY_CAPACITY_ID: &str = "explore.gallery.capacity";
/// Identifies the panel covering an empty gallery.
pub const GALLERY_EMPTY_ID: &str = "explore.gallery.empty";
/// Targets class label visibility on gallery cards.
pub const GALLERY_LABELS_ID: &str = "explore.gallery.labels";
/// Locates the gallery mask visibility switch.
pub const GALLERY_MASKS_ID: &str = "explore.gallery.masks";
/// Targets bounding boxes in the contact sheet.
pub const GALLERY_BOXES_ID: &str = "explore.gallery.boxes";
/// Locates the disclosure for gallery display options.
pub const GALLERY_OPTIONS_ID: &str = "explore.gallery.options.toggle";
/// Identifies navigation toward later gallery rows.
pub const GALLERY_LATER_ID: &str = "explore.gallery.later";
/// Targets augmented previews of training examples.
pub const AUGMENTATION_TOGGLE_ID: &str = "explore.gallery.augmentation";
#[cfg(test)]
pub const AUGMENTATION_SEED_ID: &str = "explore.gallery.augmentation.seed";
/// Locates the action for generating another augmentation preview.
pub const AUGMENTATION_REROLL_ID: &str = "explore.gallery.augmentation.reroll";
/// Identifies the action for changing shuffled sample order.
pub const RESHUFFLE_ID: &str = "explore.gallery.reshuffle";
/// Targets the selected image’s viewing surface.
pub const DETAIL_WORKSPACE_ID: &str = "explore.detail.workspace";
/// Locates forward navigation in the detail viewer.
pub const DETAIL_NEXT_ID: &str = "explore.detail.next";
/// Locates backward navigation in the detail viewer.
pub const DETAIL_PREVIOUS_ID: &str = "explore.detail.previous";
/// Identifies the action returning to the gallery.
pub const DETAIL_CLOSE_ID: &str = "explore.detail.close";
/// Targets import of the displayed detail into annotation.
pub const DETAIL_ANNOTATE_ID: &str = "explore.detail.open_annotation";
/// Locates the option to display original image dimensions.
pub const DETAIL_ORIGINAL_ID: &str = "explore.detail.source.original";
/// Targets basic enlargement of the viewed sample.
pub const DETAIL_UPSCALE_BASIC_ID: &str = "explore.detail.upscale.basic";
/// Targets the fast upscale choice for the selected image.
pub const DETAIL_UPSCALE_FAST_ID: &str = "explore.detail.upscale.fast";
/// Targets neural enlargement in the detail viewer.
pub const DETAIL_UPSCALE_NEURAL_ID: &str = "explore.detail.upscale.neural";

/// Locates the control restoring the fitted detail viewport.
pub const DETAIL_FIT_ID: &str = "explore.detail.fit";
/// Targets bounding box visibility on the viewed sample.
pub const DETAIL_BOXES_ID: &str = "explore.detail.boxes";
/// Locates mask visibility in the detail viewer.
pub const DETAIL_MASKS_ID: &str = "explore.detail.masks";
/// Targets class labels on the detailed image.
pub const DETAIL_LABELS_ID: &str = "explore.detail.labels";
/// Identifies the dataset ordering selector.
pub const ORDER_CONTROL_ID: &str = "explore.dataset.order";
#[cfg(test)]
pub(crate) const FILTER_CLASSES_ID: &str = "explore.dataset.classes";
#[cfg(test)]
pub const OVERLAY_CLASSES_ID: &str = "explore.details.overlay_classes";
/// Locates the shuffled ordering choice.
pub const ORDER_SHUFFLED_ID: &str = "explore.dataset.order.shuffled";
/// Targets the compiled range shortcut starting at index one.
pub const RANGE_START_ONE_ID: &str = "explore.dataset.range.start_one";
/// Locates the action exporting filtered samples.
pub const EXPORT_ID: &str = "explore.export.start";
/// Targets progress and status for the current dataset export.
pub const EXPORT_STATUS_ID: &str = "explore.export.status";
/// Identifies the action clearing visible overlay classes.
pub const OVERLAY_NONE_ID: &str = "explore.details.overlay.none";

/// Explore input dispatched to the owning pane or local disclosure.
#[derive(Debug, Clone)]
pub enum Message {
    /// Change visibility of the data loading controls.
    LoadingOptions(
        /// Expand the loading options when true.
        bool,
    ),
    /// Change visibility of rendering details.
    RenderDetails(
        /// Whether the details section should be expanded.
        bool,
    ),
    /// Filter displayed class names in the sample inclusion picker.
    SearchIncluded(
        /// Search text independent of actual sample membership.
        String,
    ),
    /// Filter class names shown in the overlay picker.
    SearchVisible(
        /// Search text independent of actual overlay visibility.
        String,
    ),
    /// Forward input from the dataset and filter pane.
    Dataset(
        /// Source, loading or sample criterion change.
        dataset::Message,
    ),
    /// Handle interaction with the gallery or its toolbar.
    Gallery(
        /// Gallery input including measurement and scrolling events.
        gallery::Message,
    ),
    /// Route an action against the selected image.
    Detail(
        /// Viewer navigation, source or overlay command.
        detail::Message,
    ),
    /// Handle changes from the sample information pane.
    Details(
        /// Export, output destination or overlay membership input.
        details::Message,
    ),
}

/// Application work produced after a local Explore update.
#[derive(Debug, Clone)]
pub enum Outcome {
    /// Open the installed source once settings and geometry permit.
    OpenRequested,
    /// Cancel the current Explore operation.
    StopRequested,
    /// Start exporting the settled sample selection.
    ExportRequested,
    /// Cancel an active export when cancellation is available.
    CancelExportRequested,
    /// Open a registered picker for an Explore setting.
    DialogRequested(
        /// Stable field identity supplied to the picker service.
        u64,
    ),
    /// Schedule persistence of changed Explore preferences.
    SettingsEdited(
        /// Submission deadline or immediate settings action.
        EditSchedule,
    ),
    /// Import the displayed sample into the annotation workspace.
    OpenAnnotationRequested,
    /// Start enlargement of the displayed detail image.
    UpscaleRequested(
        /// Upscaling algorithm chosen for the current sample.
        crate::generated::UpscaleKernel,
    ),
    /// Submit updated sample criteria and associated overlay state.
    FilterEdited(
        /// Complete filter request based on the currently presented choices.
        crate::generated::ExploreFilterUpdate,
    ),
    /// Generate a new ordering for shuffled samples.
    RerollRequested,
    /// Submit a change to training augmentation previews.
    AugmentationUpdated(
        /// Requested augmentation display preference.
        crate::generated::ExploreAugmentationUpdate,
    ),
    /// Request another augmented rendering of the same samples.
    AugmentationRerollRequested,
    /// Persist the requested detail display mode.
    DetailUpdated(
        /// Original-dimensions choice for the current viewer.
        crate::generated::ExploreDetailUpdate,
    ),
    /// Submit revised annotation visibility for Explore images.
    OverlayUpdated(
        /// Complete overlay choices after the local edit.
        crate::generated::ExploreOverlay,
    ),
    /// Reposition the gallery’s retained scrollable.
    ScrollRequested(
        /// Vertical offset in logical pixels from the gallery origin.
        f32,
    ),
    /// Open a sample selected through the gallery surface.
    ImageSelected(
        /// Compiled sample index captured by the gesture.
        u32,
    ),
    /// Navigate to the previous matching sample.
    PreviousRequested,
    /// Navigate to the following matching sample.
    NextRequested,
    /// Leave the viewer and reveal the retained gallery.
    CloseDetailRequested,
    /// Reconsider pending gallery work after a layout measurement.
    LayoutMeasured,
    /// Submit updated geometry for visible gallery rows.
    ViewportChanged(
        /// Requested native viewport derived from the measured scroll position.
        crate::generated::ExploreViewportUpdate,
    ),
}

/// Retains Explore interaction state independently of application snapshots.
#[derive(Default)]
pub struct Component {
    /// Shared binding used to route gallery and detail pointer input.
    pub(crate) input: crate::workspace_input::Binding,
    /// Local selections, measurements and outstanding edits.
    state: state::State,
}

impl Component {
    /// Borrow current Explore state for display or admission decisions.
    pub(crate) fn state(&self) -> &state::State {
        &self.state
    }

    /// Borrow interaction state exclusively for reconciling application events.
    pub(crate) fn state_mut(&mut self) -> &mut state::State {
        &mut self.state
    }

    /// Reconcile the latest Explore snapshot without forcing bootstrap.
    pub fn rebase(&mut self, model: &ApplicationModel) {
        self.state.rebase(model.explore.snapshot.as_ref(), false);
    }

    /// Initialize retained Explore state from a fresh model snapshot.
    pub fn bootstrap(&mut self, model: &ApplicationModel) {
        self.state.rebase(model.explore.snapshot.as_ref(), true);
    }

    /// Handle local interaction or return an application action, propagating invalid edits.
    pub fn update(
        &mut self,
        application: &mut ApplicationModel,
        settings: &mut SettingsModel,
        message: Message,
    ) -> Result<Option<Outcome>, String> {
        let model = &mut application.explore;
        let outcome = match message {
            Message::LoadingOptions(visible) => {
                self.state.loading_options = visible;
                return Ok(None);
            }
            Message::RenderDetails(visible) => {
                self.state.render_details = visible;
                return Ok(None);
            }
            Message::SearchIncluded(query) => {
                self.state.included_search = query;
                return Ok(None);
            }
            Message::SearchVisible(query) => {
                self.state.visible_search = query;
                return Ok(None);
            }
            Message::Dataset(message) => {
                match dataset::update(&self.state, model, settings, message)? {
                    dataset::Outcome::OpenRequested => Outcome::OpenRequested,
                    dataset::Outcome::StopRequested => Outcome::StopRequested,
                    dataset::Outcome::DialogRequested(id) => Outcome::DialogRequested(id),
                    dataset::Outcome::SettingsEdited(schedule) => Outcome::SettingsEdited(schedule),
                    dataset::Outcome::FilterEdited(request) => Outcome::FilterEdited(request),
                }
            }
            Message::Gallery(message) => {
                match gallery::update(&mut self.state, model.snapshot.as_ref(), settings, message)?
                {
                    None => return Ok(None),
                    Some(outcome) => match outcome {
                        gallery::Outcome::ScrollRequested(offset) => {
                            Outcome::ScrollRequested(offset)
                        }
                        gallery::Outcome::OverlayUpdated(overlay) => {
                            Outcome::OverlayUpdated(overlay)
                        }
                        gallery::Outcome::RerollRequested => Outcome::RerollRequested,
                        gallery::Outcome::AugmentationUpdated(request) => {
                            Outcome::AugmentationUpdated(request)
                        }
                        gallery::Outcome::AugmentationRerollRequested => {
                            Outcome::AugmentationRerollRequested
                        }
                        gallery::Outcome::ImageSelected(index) => Outcome::ImageSelected(index),
                        gallery::Outcome::LayoutMeasured => Outcome::LayoutMeasured,
                        gallery::Outcome::ViewportChanged(viewport) => {
                            Outcome::ViewportChanged(viewport)
                        }
                        gallery::Outcome::SettingsEdited(schedule) => {
                            Outcome::SettingsEdited(schedule)
                        }
                    },
                }
            }
            Message::Detail(message) => match detail::update(&mut self.state, model, message)? {
                None => return Ok(None),
                Some(outcome) => match outcome {
                    detail::Outcome::PreviousRequested => Outcome::PreviousRequested,
                    detail::Outcome::NextRequested => Outcome::NextRequested,
                    detail::Outcome::CloseRequested => Outcome::CloseDetailRequested,
                    detail::Outcome::OpenAnnotationRequested => Outcome::OpenAnnotationRequested,
                    detail::Outcome::UpscaleRequested(kernel) => Outcome::UpscaleRequested(kernel),
                    detail::Outcome::DetailUpdated(request) => Outcome::DetailUpdated(request),
                    detail::Outcome::OverlayUpdated(overlay) => Outcome::OverlayUpdated(overlay),
                },
            },
            Message::Details(message) => details::update(&self.state, model, settings, message)?,
        };
        Ok(Some(outcome))
    }

    /// Render Explore with the retained state and a shared input binding.
    pub fn view<'a>(
        &'a self,
        model: &'a ApplicationModel,
        settings: &'a SettingsModel,
        surface: Option<Surface>,
        width: f32,
    ) -> Element<'a, Message> {
        view(
            &self.state,
            model,
            settings,
            surface,
            width,
            self.input.clone(),
        )
    }
}

/// Apply a draft mutation with debounced Explore persistence.
pub fn settings_edit(
    settings: &mut SettingsModel,
    apply: impl FnOnce(&mut crate::generated::GuiSettingsState) -> crate::generated::SettingsChange,
) -> Result<EditSchedule, String> {
    settings.edit(EditCadence::Debounced, apply)
}

/// Copy presented criteria for editing or report missing filter settings.
pub fn filter_edit(
    state: &state::State,
    model: &ExploreModel,
    apply: impl FnOnce(&mut crate::generated::ExploreFilterUpdate),
) -> Result<crate::generated::ExploreFilterUpdate, String> {
    let mut request = state
        .presented_filter(model.snapshot.as_ref())
        .ok_or_else(|| "Explore filter settings are not installed".to_owned())?
        .to_owned();
    apply(&mut request);
    Ok(request)
}

/// Arrange dataset, gallery and details panes with a matching detail surface when present.
pub fn view<'a>(
    state: &'a state::State,
    model: &'a ApplicationModel,
    settings: &'a SettingsModel,
    surface: Option<Surface>,
    width: f32,
    input: crate::workspace_input::Binding,
) -> Element<'a, Message> {
    let layout = PaneLayout::new(width);
    let center_width = layout.center;
    let paired = crate::presentation_surface::explore_display(surface);
    let gallery = match &paired {
        Some(crate::presentation_surface::ExploreDisplay::Gallery(surface, metadata)) => {
            Some((*surface, metadata.clone()))
        }
        _ => None,
    };
    let detail = match paired {
        Some(crate::presentation_surface::ExploreDisplay::Detail(surface, content)) => Some(
            detail::view(state, model, settings, surface, content, input.clone())
                .map(Message::Detail),
        ),
        _ => None,
    };
    let featured = gallery
        .as_ref()
        .and_then(|(_, content)| state.featured(&content.metadata));
    let source = model
        .settings_snapshot
        .as_ref()
        .filter(|_| layout.command)
        .map(|s| s.exploresource.compiledsource.clone())
        .unwrap_or_default();
    crate::studio::explore_frame::view(
        width,
        layout,
        source,
        detail.is_some(),
        dataset::view(state, model, settings),
        gallery::view(state, model, settings, gallery, center_width, input).map(Message::Gallery),
        details::view(state, model, settings, featured),
        (!settings.has_local_edits()
            && !state.filter_pending()
            && model.explore_export_available())
        .then_some(Message::Details(details::Message::Export)),
        detail,
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn export_events_update_drawn_progress_without_a_new_preview() {
        use crate::generated::{ApplicationEvent, ExploreExportChanged, ExploreExportStatus};
        use iced::advanced::Renderer as _;
        use iced::advanced::{Layout, layout, mouse, renderer, widget};
        use iced::{Color, Rectangle, Size};
        let mut renderer = crate::test_support::widgets::renderer();
        crate::presentation_surface::reset_test_releases();
        let (mut model, physical) = crate::view_model::test_support::explore_presentation();
        let before = crate::presentation_surface::metadata::product(physical).unwrap();
        let original = model.explore.snapshot.clone().unwrap();
        let state = state::State::default();
        let settings = SettingsModel::default();
        let bounds = Rectangle::with_size(Size::new(300.0, 1800.0));
        let viewport =
            iced::widget::shader::Viewport::with_physical_size(Size::new(300, 1800), 1.0);
        let mut images = Vec::new();
        for (revision, completed) in [(1, 1), (2, 200)] {
            let mut progress = original.datasetexport.clone();
            progress.revision = revision;
            progress.status = ExploreExportStatus::Running;
            progress.total = 400;
            progress.processed = completed;
            progress.written = completed;
            model.reduce_event(ApplicationEvent::ExploreExploreExportChanged(
                ExploreExportChanged { snapshot: progress },
            ));
            let current = model.explore.snapshot.as_ref().unwrap();
            assert_eq!(current.revision, original.revision);
            assert_eq!(
                crate::view_model::test_support::current_explore_frame().as_ref(),
                Some(&before)
            );
            let mut view = details::view(&state, &model, &settings, None);
            let mut tree = widget::Tree::new(&view);
            tree.diff(view.as_widget_mut());
            let node = view.as_widget_mut().layout(
                &mut tree,
                &renderer,
                &layout::Limits::new(Size::ZERO, bounds.size()),
            );
            renderer.reset(bounds);
            view.as_widget().draw(
                &tree,
                &mut renderer,
                &crate::fluent_theme::app_theme(false),
                &renderer::Style::default(),
                Layout::new(&node),
                mouse::Cursor::Unavailable,
                &bounds,
            );
            images.push(renderer.screenshot(&viewport, Color::WHITE));
        }
        assert!(
            images[0]
                .iter()
                .zip(&images[1])
                .filter(|(a, b)| a != b)
                .count()
                > 20,
            "Completion events must change the drawn export counter"
        );
    }

    #[test]
    fn graphics_first_detail_composes_with_its_paired_identity_without_logical_detail() {
        for logical in 0..3 {
            crate::presentation_surface::reset_test_releases();
            let (mut model, frame) = crate::view_model::test_support::explore_presentation();
            let expected_frame = crate::presentation_surface::metadata::product(frame).unwrap();
            let expected = model.explore.snapshot.clone().unwrap();
            assert!(crate::presentation_surface::accept_publication(frame));
            let surface = crate::presentation_surface::metadata::surface(frame).unwrap();
            match logical {
                0 => model.explore.snapshot = None,
                1 => {
                    model.explore.snapshot.as_mut().unwrap().mode =
                        crate::generated::ExploreMode::Gallery
                }
                _ => {
                    let changed = model.explore.snapshot.as_mut().unwrap();
                    changed.selectedimage = Some(99);
                    changed.detail.showoriginaldimensions = !expected.detail.showoriginaldimensions;
                    changed.overlay.showlabels = !expected.overlay.showlabels;
                }
            }
            let Some(crate::presentation_surface::ExploreDisplay::Detail(shown, content)) =
                crate::presentation_surface::explore_display(Some(surface))
            else {
                panic!("accepted detail selects its physical composition");
            };
            assert_eq!(shown.frame, Some(frame));
            assert_eq!(
                content.viewer_identity(),
                expected
                    .selectedimage
                    .map(|image| (expected.dataset.identity, image))
            );
            assert_eq!(content.overlay(), &expected.overlay);
            assert_eq!(content.frame(), &expected_frame);
            let state = state::State::default();
            assert_eq!(
                state.detail_original(&content),
                expected.detail.showoriginaldimensions
            );
            let settings = SettingsModel::default();
            drop(view(
                &state,
                &model,
                &settings,
                Some(surface),
                1200.0,
                crate::workspace_input::Binding::default(),
            ));
            crate::presentation_surface::retire_publication(frame);
            crate::presentation_surface::assert_releases(&[frame]);
        }
    }

    #[test]
    fn explore_preserves_supported_widths_and_scales_each_wide_pane() {
        for width in [1020.0, 1200.0, 1500.0, 1920.0, 2560.0] {
            let layout = PaneLayout::new(width);
            assert!(layout.setup > 0.0 && layout.inspector > 0.0);
            assert!(layout.center > layout.inspector && layout.center > layout.setup);
            assert!(
                (layout.setup
                    + layout.center
                    + layout.inspector
                    + 2.0 * crate::studio::layout::number(crate::studio::layout::Number::PaneGap)
                    - width)
                    .abs()
                    < 0.01
            );
        }
    }
}
