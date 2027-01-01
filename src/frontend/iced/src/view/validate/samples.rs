use crate::fluent_theme::Element;
use crate::generated::{ValidationImageMetadata, ValidationOverlays, ValidationSampleIdentity};
use crate::presentation_surface::{self, Surface};
use crate::studio::{validation_controls, validation_fit};
use crate::view::image_viewer::{UpscaleIds, UpscaleOptions};
use crate::view::workflow::overlay_controls::OverlayOptions;
use crate::view_model::ApplicationModel;

/// Stable input target for the validation sample grid.
pub const ATLAS_ID: &str = "validate.samples.atlas";
/// Control identities for the detail viewer's available upscaling modes.
const UPSCALE: UpscaleIds = UpscaleIds {
    basic: "validate.detail.upscale.basic",
    fast: "validate.detail.upscale.fast",
    neural: "validate.detail.upscale.neural",
};
/// Describes interaction with validation samples or their overlays.
#[derive(Debug, Clone)]
pub enum Message {
    /// Resolve an atlas gesture against its captured hit metadata.
    Atlas(
        /// Pointer event associated with an exact displayed atlas.
        AtlasInput,
    ),
    /// Open an available sample in the detail viewer.
    Select(
        /// Dataset sample identity selected by atlas or neighbor navigation.
        ValidationSampleIdentity,
    ),
    /// Leave the detailed sample and return to the atlas.
    Close,
    /// Request a fresh fit of the current detail image.
    Fit,
    /// Choose whether to display the original detail image.
    Original(
        /// Requested original-image preference for local display.
        bool,
    ),
    /// Toggle labels locally for one overlay source.
    Labels(
        /// True for ground truth and false for predictions.
        bool,
        /// Whether labels should be visible for this source.
        bool,
    ),
    /// Request an updated native overlay selection.
    Overlays(
        /// Complete overlay settings preserving unchanged display choices.
        ValidationOverlays,
    ),
    /// Request an upscaled version of the selected sample.
    Upscale(
        /// Image upscaling kernel chosen in detail controls.
        crate::generated::UpscaleKernel,
    ),
    /// Open the selected validation image for annotation.
    OpenAnnotation,
}
/// Identifies the displayed atlas used to resolve pointer hits.
#[derive(Debug, Clone, PartialEq)]
struct AtlasSource {
    /// Surface identity formed from both halves of the presentation binding.
    binding: (u64, u64),
    /// Exact frame metadata accompanying the rendered atlas.
    frame: crate::generated::VisualFrame,
    /// Content identity used to recognize republication of the same atlas.
    content: u64,
}
/// Captures an atlas interaction with its originating sample mapping.
#[derive(Debug, Clone)]
pub struct AtlasInput {
    /// Displayed binding, frame and content at hit testing time.
    source: AtlasSource,
    /// Gesture phase determining whether to select or release.
    kind: presentation_surface::SurfaceGestureKind,
    /// Available sample under the pointer, if any.
    selected: Option<ValidationSampleIdentity>,
    /// Whether the event reports a held pointer.
    pressed: bool,
}
/// Suppresses repeated selections during a press on the same atlas cell.
#[derive(Default)]
struct AtlasInteraction {
    /// Most recently displayed atlas, absent in detail mode.
    source: Option<AtlasSource>,
    /// Sample already dispatched during the current pointer hold.
    pressed: Option<ValidationSampleIdentity>,
}
impl AtlasInteraction {
    /// Refresh exact hit metadata while retaining a hold across revisions of the same binding,
    /// frame source and content.
    fn synchronize(&mut self, source: Option<AtlasSource>) {
        // Publication revisions carry exact hit metadata, but do not end a hold
        // on the same retained atlas.
        let same_source = self
            .source
            .as_ref()
            .zip(source.as_ref())
            .is_some_and(|(old, new)| {
                old.binding == new.binding
                    && old.frame.source == new.frame.source
                    && old.content == new.content
            });
        if !same_source {
            self.pressed = None;
        }
        self.source = source;
    }
    /// Reject stale atlas events, emitting each changed pressed sample once and clearing on release
    /// or cancellation.
    fn input(&mut self, input: AtlasInput) -> Option<ValidationSampleIdentity> {
        if self.source.as_ref() != Some(&input.source) {
            return None;
        }
        match input.kind {
            presentation_surface::SurfaceGestureKind::Pointer if input.pressed => {
                let selected = input.selected?;
                if self.pressed.as_ref() == Some(&selected) {
                    return None;
                }
                self.pressed = Some(selected.clone());
                Some(selected)
            }
            presentation_surface::SurfaceGestureKind::Pointer
            | presentation_surface::SurfaceGestureKind::End
            | presentation_surface::SurfaceGestureKind::Cancel => {
                self.pressed = None;
                None
            }
            presentation_surface::SurfaceGestureKind::Viewport => None,
        }
    }
}
/// Provides optional overlay controls for the displayed validation.
pub(crate) struct ValidationControls<'a> {
    /// Available layers when a validation snapshot exists.
    pub(crate) layers: Option<Layers<'a>>,
}

/// Combines local label flags with requested native layer visibility.
pub(crate) struct Layers<'a> {
    /// Borrowed complete selection used to preserve unrelated overlay settings.
    pub(crate) selection: &'a ValidationOverlays,
    /// Ground truth boxes, masks, keypoints and local label controls.
    pub(crate) gt: OverlayOptions,
    /// Prediction boxes, masks, keypoints and local label controls.
    pub(crate) pred: OverlayOptions,
}

impl<'a> Layers<'a> {
    /// Build separate layer controls while allowing labels to change independently.
    fn new(selection: &'a ValidationOverlays, ui: &Component, editable: bool) -> Self {
        let layer = |prefix, labels, boxes, masks, keypoints| OverlayOptions {
            prefix,
            labels,
            boxes,
            masks,
            keypoints,
            labels_enabled: true,
            editable,
        };
        Self {
            selection,
            gt: layer(
                "validate.gt",
                ui.ground_truth,
                selection.groundtruthboxes,
                selection.groundtruthmasks,
                selection.groundtruthkeypoints,
            ),
            pred: layer(
                "validate.pred",
                ui.prediction,
                selection.predictionboxes,
                selection.predictionmasks,
                selection.predictionkeypoints,
            ),
        }
    }
}

/// Route labels locally and require a displayed selection when replacing a native overlay field.
fn overlay_message(
    current: Option<&ValidationOverlays>,
    action: validation_controls::Action,
) -> Message {
    use validation_controls::Action;
    let next = || {
        current
            .expect("overlay controls require a displayed validation")
            .clone()
    };
    Message::Overlays(match action {
        Action::LayersGtLabels(value) => return Message::Labels(true, value),
        Action::LayersPredLabels(value) => return Message::Labels(false, value),
        Action::LayersGtLayer(groundtruthlayer) => ValidationOverlays {
            groundtruthlayer,
            ..next()
        },
        Action::LayersPredLayer(predictionlayer) => ValidationOverlays {
            predictionlayer,
            ..next()
        },
        Action::LayersGtKeypoints(groundtruthkeypoints) => ValidationOverlays {
            groundtruthkeypoints,
            ..next()
        },
        Action::LayersPredKeypoints(predictionkeypoints) => ValidationOverlays {
            predictionkeypoints,
            ..next()
        },
        Action::LayersGtMasks(groundtruthmasks) => ValidationOverlays {
            groundtruthmasks,
            ..next()
        },
        Action::LayersPredMasks(predictionmasks) => ValidationOverlays {
            predictionmasks,
            ..next()
        },
        Action::LayersGtBoxes(groundtruthboxes) => ValidationOverlays {
            groundtruthboxes,
            ..next()
        },
        Action::LayersPredBoxes(predictionboxes) => ValidationOverlays {
            predictionboxes,
            ..next()
        },
        Action::DisplayUncertainty(uncertainty) => ValidationOverlays {
            uncertainty,
            ..next()
        },
    })
}

impl crate::studio::Page for ValidationControls<'_> {
    /// Scope sample overlay actions to Validate.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Validate;
}

/// Exposes image fitting and original display choices for one detail view.
pub(crate) struct SampleFit {
    /// Whether a fresh fit can be requested.
    pub(crate) fit: bool,
    /// Whether original-image display is selected.
    pub(crate) original: bool,
}

impl crate::studio::Page for SampleFit {
    /// Bind detail image fit controls to validation.
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Validate;
}

/// Maintains sample display preferences and pointer state across renders.
pub struct Component {
    /// Whether ground truth labels are drawn locally.
    ground_truth: bool,
    /// Whether predicted labels are drawn locally.
    prediction: bool,
    /// Wrapping counter signaling a new detail viewport fit.
    fit_revision: u64,
    /// Local preference for displaying original image geometry.
    original: bool,
    /// Interior state recording the rendered atlas and any held sample.
    atlas: std::cell::RefCell<AtlasInteraction>,
}
impl Default for Component {
    /// Show both label sets and original imagery with no active atlas press.
    fn default() -> Self {
        Self {
            ground_truth: true,
            prediction: true,
            fit_revision: 0,
            original: true,
            atlas: Default::default(),
        }
    }
}
impl Component {
    /// Always capture display settings and local label flags, using default overlays when the
    /// validation snapshot is absent.
    pub fn capture_preview(
        &self,
        snapshot: Option<&crate::generated::ValidationSnapshot>,
        display: crate::generated::ValidationDisplaySettings,
    ) -> crate::generated::ValidationRunPreview {
        let mut preview = crate::generated::default_request_validationStartpreview()
            .expect("canonical validation Start preview default");
        if let Some(snapshot) = snapshot {
            preview.overlays = snapshot.overlayselection.value.clone();
        }
        preview.display = display;
        preview.groundtruthlabels = self.ground_truth;
        preview.predictionlabels = self.prediction;
        preview
    }
    /// Resolve pressed atlas samples and apply local display changes, forwarding remaining
    /// requests.
    pub fn update(&mut self, message: Message) -> Option<Message> {
        match message {
            Message::Atlas(input) => self.atlas.get_mut().input(input).map(Message::Select),
            Message::Labels(ground_truth, value) => {
                if ground_truth {
                    self.ground_truth = value;
                } else {
                    self.prediction = value;
                }
                None
            }
            Message::Original(value) => {
                self.original = value;
                None
            }
            Message::Fit => {
                self.fit_revision = self.fit_revision.wrapping_add(1);
                None
            }
            message => Some(message),
        }
    }
    /// Arrange available validation layer controls into image viewer groups.
    pub fn controls<'a>(
        &self,
        model: &'a crate::view_model::ApplicationModel,
    ) -> Element<'a, Message> {
        crate::view::image_viewer::control_groups(self.control_groups(model))
    }
    /// Enable native overlay changes only when navigation permits and the selected sample has no
    /// conflicting pending overlay.
    fn control_groups<'a>(
        &self,
        model: &'a crate::view_model::ApplicationModel,
    ) -> Vec<Element<'a, Message>> {
        let layers = model.workflow.validation.as_ref().map(|snapshot| {
            let selection = &snapshot.overlayselection.value;
            let available = model.validation_navigation_available()
                && (snapshot.sampleselectionrevision == 0 || *selection == snapshot.overlays);
            Layers::new(selection, self, available)
        });
        let current = layers.as_ref().map(|layers| layers.selection);
        let display = ValidationControls { layers };
        validation_controls::view(&validation_controls::State::default(), &display)
            .into_iter()
            .map(|widget| widget.map(move |action| overlay_message(current, action)))
            .collect()
    }
    /// Render a fixed sample grid with exact hit metadata or clear its binding when no atlas is
    /// displayed.
    pub fn atlas<'a>(
        &self,
        paired: Option<(
            Surface,
            std::sync::Arc<presentation_surface::labels::ValidationContent>,
        )>,
        settings: &crate::view::settings::SettingsModel,
        input: crate::workspace_input::Binding,
        model: &ApplicationModel,
    ) -> Element<'a, Message> {
        let show_fps = crate::workspace_fps::enabled(settings)
            && !paired
                .as_ref()
                .is_some_and(|(_, content)| content.metadata.detail);
        let (surface, labels, local) = match paired.filter(|(_, content)| !content.metadata.detail)
        {
            Some((surface, content)) => {
                let source = AtlasSource {
                    binding: (surface.high, surface.low),
                    frame: content.metadata.frame.clone(),
                    content: content.metadata.contentidentity,
                };
                self.atlas.borrow_mut().synchronize(Some(source.clone()));
                let hit_metadata = content.metadata.clone();
                let local: std::sync::Arc<
                    dyn Fn(presentation_surface::SurfaceGesture) -> Option<Message> + Send + Sync,
                > = std::sync::Arc::new(move |gesture| {
                    if gesture.kind == presentation_surface::SurfaceGestureKind::Viewport {
                        return None;
                    }
                    Some(Message::Atlas(AtlasInput {
                        source: source.clone(),
                        kind: gesture.kind,
                        selected: hit(
                            &hit_metadata,
                            gesture.sample.content_x,
                            gesture.sample.content_y,
                        ),
                        pressed: gesture.sample.pressed,
                    }))
                });
                (
                    surface,
                    presentation_surface::labels::Source::Validation(
                        content,
                        self.ground_truth,
                        self.prediction,
                    ),
                    Some(local),
                )
            }
            None => {
                self.atlas.borrow_mut().synchronize(None);
                (
                    Surface::empty(),
                    presentation_surface::labels::Source::Hidden,
                    None,
                )
            }
        };
        presentation_surface::labels::view(
            presentation_surface::Program {
                live_capture: None,
                surface,
                show_fps,
                input: Some(input.for_source(
                    crate::generated::PresentationSourceKind::Validation,
                    0,
                    None,
                )),
                local,
                publish: None,
                placement: presentation_surface::Placement::FixedGrid {
                    columns: ValidationImageMetadata::ATLAS_COLUMNS,
                    rows: ValidationImageMetadata::ATLAS_ROWS,
                },
                role: presentation_surface::Role::Auxiliary,
                control_id: ATLAS_ID,
            },
            labels,
            surface.frame.is_some()
                && model
                    .workflow
                    .validation
                    .as_ref()
                    .is_some_and(|s| s.operation.active),
        )
    }
    /// Render a paired detail image requiring a selected identity, gating navigation, annotation
    /// and upscale actions.
    pub fn detail<'a>(
        &self,
        surface: Surface,
        content: std::sync::Arc<presentation_surface::labels::ValidationContent>,
        model: &'a crate::view_model::ApplicationModel,
        settings: &crate::view::settings::SettingsModel,
        input: crate::workspace_input::Binding,
    ) -> Element<'a, Message> {
        let selected = content
            .metadata
            .selected
            .as_ref()
            .expect("paired validation detail identity");
        let (previous, next) = neighbors(&content.metadata);
        let available = model.validation_navigation_available();
        let mut shown = surface;
        shown.fit_revision = self.fit_revision;
        shown.configure_original(content.frame(), &content.metadata.frame, self.original);
        let image = crate::view::image_viewer::image(
            shown,
            presentation_surface::labels::Source::Validation(
                content.clone(),
                self.ground_truth,
                self.prediction,
            ),
            Some(input.for_source(content.frame().source.kind, 0, None)),
            crate::workspace_fps::enabled(settings),
            "validate.detail.image",
            model.viewer_upscale_busy(),
        );
        let fit = validation_fit::view(
            &validation_fit::State::default(),
            &SampleFit {
                fit: true,
                original: self.original,
            },
        )
        .map(|action| match action {
            validation_fit::Action::SampleFit => Message::Fit,
            validation_fit::Action::SampleOriginal(value) => Message::Original(value),
        });
        let source = crate::view::image_viewer::control_groups(
            std::iter::once(fit).chain(self.control_groups(model)),
        );
        crate::view::image_viewer::panel(
            selected.datasetindex,
            image,
            source.into(),
            crate::view::image_viewer::PanelIds {
                image: "validate.detail.image",
                previous: "validate.detail.previous",
                next: "validate.detail.next",
                close: "validate.detail.close",
                annotate: "validate.detail.annotate",
            },
            previous.filter(|_| available).map(Message::Select),
            next.filter(|_| available).map(Message::Select),
            available.then_some(Message::Close),
            (model.annotation_import_available() && !settings.has_local_edits())
                .then_some(Message::OpenAnnotation),
            UpscaleOptions::new(
                UPSCALE,
                model.displayed_upscale_kernel(),
                model
                    .requested_upscale
                    .as_ref()
                    .map(|request| request.kernel),
                model.upscale_start_available(),
                None,
            ),
            Message::Upscale,
        )
    }
}
/// Resolve finite in-bounds image pixels to available atlas samples, rejecting detail frames.
pub fn hit(
    metadata: &crate::generated::ValidationImageMetadata,
    x: f32,
    y: f32,
) -> Option<ValidationSampleIdentity> {
    let extent = &metadata.frame.extent;
    if metadata.detail
        || !x.is_finite()
        || !y.is_finite()
        || x < 0.0
        || y < 0.0
        || x >= extent.width as f32
        || y >= extent.height as f32
    {
        return None;
    }
    let columns = ValidationImageMetadata::ATLAS_COLUMNS;
    let rows = ValidationImageMetadata::ATLAS_ROWS;
    let column = (x * columns as f32 / extent.width as f32) as u32;
    let row = (y * rows as f32 / extent.height as f32) as u32;
    metadata
        .samples
        .get((row * columns + column) as usize)
        .filter(|sample| sample.available)
        .map(|sample| sample.identity.clone())
}
/// Find the nearest available samples before and after the selected identity without wrapping.
fn neighbors(
    metadata: &crate::generated::ValidationImageMetadata,
) -> (
    Option<ValidationSampleIdentity>,
    Option<ValidationSampleIdentity>,
) {
    let Some(index) = metadata
        .samples
        .iter()
        .position(|sample| Some(&sample.identity) == metadata.selected.as_ref())
    else {
        return (None, None);
    };
    let previous = metadata.samples[..index]
        .iter()
        .rev()
        .find(|sample| sample.available);
    let next = metadata.samples[index + 1..]
        .iter()
        .find(|sample| sample.available);
    (
        previous.map(|sample| sample.identity.clone()),
        next.map(|sample| sample.identity.clone()),
    )
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn accepted_preview_keeps_local_labels_and_threshold_after_viewer_edits() {
        let mut component = Component::default();
        component.update(Message::Labels(true, false));
        let captured = component.capture_preview(
            None,
            crate::generated::ValidationDisplaySettings {
                confidencethreshold: 0.437,
            },
        );
        component.update(Message::Labels(true, true));
        component.update(Message::Labels(false, false));
        assert!(!captured.groundtruthlabels);
        assert!(captured.predictionlabels);
        assert_eq!(captured.display.confidencethreshold, 0.437);
        let later = component.capture_preview(
            None,
            crate::generated::default_request_validationStartpreview()
                .unwrap()
                .display,
        );
        assert!(later.groundtruthlabels);
        assert!(!later.predictionlabels);
    }

    #[test]
    fn layers_keep_local_labels_enabled_and_emit_one_complete_native_selection() {
        use validation_controls::Action;
        let mut ui = Component::default();
        ui.update(overlay_message(None, Action::LayersGtLabels(false)));
        ui.update(overlay_message(None, Action::LayersPredLabels(true)));
        let selection = ValidationOverlays {
            predictionboxes: false,
            predictionmasks: true,
            predictionkeypoints: false,
            groundtruthboxes: true,
            groundtruthmasks: false,
            groundtruthkeypoints: true,
            predictionlayer: true,
            groundtruthlayer: false,
            uncertainty: false,
        };
        let layers = Layers::new(&selection, &ui, false);
        assert!(!layers.gt.editable && !layers.pred.editable);
        assert!(layers.gt.labels_enabled && layers.pred.labels_enabled);
        assert!(!layers.gt.labels && layers.pred.labels);
        assert!(layers.gt.boxes && !layers.gt.masks && layers.gt.keypoints);
        assert!(!layers.pred.boxes && layers.pred.masks && !layers.pred.keypoints);
        for (action, expected) in [
            (
                Action::LayersGtMasks(true),
                ValidationOverlays {
                    groundtruthmasks: true,
                    ..selection.clone()
                },
            ),
            (
                Action::LayersPredKeypoints(true),
                ValidationOverlays {
                    predictionkeypoints: true,
                    ..selection.clone()
                },
            ),
            (
                Action::DisplayUncertainty(true),
                ValidationOverlays {
                    uncertainty: true,
                    ..selection.clone()
                },
            ),
        ] {
            assert!(
                matches!(overlay_message(Some(&selection), action), Message::Overlays(next) if next == expected)
            );
        }
        let kernel = crate::generated::UpscaleKernel::ShiftLut;
        let picker = UpscaleOptions::new(UPSCALE, Some(kernel), Some(kernel), true, None);
        assert_eq!(
            picker
                .iter()
                .map(|choice| (choice.id, choice.active, choice.pending))
                .collect::<Vec<_>>(),
            [
                ("validate.detail.upscale.basic", false, false),
                ("validate.detail.upscale.fast", true, false),
                ("validate.detail.upscale.neural", false, false),
            ]
        );
    }

    use presentation_surface::SurfaceGestureKind;

    #[test]
    fn rendered_groups_wrap_with_twenty_pixel_gaps_and_hidden_controls_keep_modal_bounds() {
        use iced::advanced::{Layout, layout, widget};
        let renderer = crate::test_support::widgets::renderer();
        let component = Component::default();
        let model = crate::view_model::test_support::bootstrapped();
        struct Bounds(std::collections::BTreeMap<String, iced::Rectangle>, usize);
        impl widget::Operation for Bounds {
            fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
                operate(self);
            }
            fn focusable(
                &mut self,
                _: Option<&widget::Id>,
                _: iced::Rectangle,
                _: &mut dyn widget::operation::Focusable,
            ) {
                self.1 += 1;
            }
            fn container(&mut self, id: Option<&widget::Id>, bounds: iced::Rectangle) {
                for name in ["validate.gt.group", "validate.pred.group"] {
                    if id == Some(&widget::Id::from(name)) {
                        self.0.insert(name.to_owned(), bounds);
                    }
                }
            }
        }
        for width in [1000.0, 455.0, 300.0] {
            let mut controls = component.controls(&model);
            let mut tree = widget::Tree::new(&controls);
            tree.diff(&mut controls);
            let limits = layout::Limits::new(iced::Size::ZERO, iced::Size::new(width, 1000.0));
            let node = controls
                .as_widget_mut()
                .layout(&mut tree, &renderer, &limits);
            let mut bounds = Bounds(Default::default(), 0);
            controls
                .as_widget_mut()
                .operate(&mut tree, Layout::new(&node), &renderer, &mut bounds);
            let gt = bounds.0["validate.gt.group"];
            let det = bounds.0["validate.pred.group"];
            if width >= 455.0 {
                // Compare the actual square and text line height with the two-line
                // toolbar group to catch an extra row in the atlas.
                assert!(gt.height < 48.0 && det.height < 48.0);
                assert!(gt.width <= width && det.width <= width);
            }
            if width > 500.0 {
                assert_eq!(det.x - gt.x - gt.width, 20.0);
                assert_eq!(det.y, gt.y);
            } else {
                assert_eq!(det.y - gt.y - gt.height, 20.0);
                assert_eq!(det.x, gt.x);
            }
            let mut footprint: Element<'_, Message> =
                crate::view::image_viewer::control_footprint(component.controls(&model));
            let mut tree = widget::Tree::new(&footprint);
            tree.diff(&mut footprint);
            let hidden = footprint
                .as_widget_mut()
                .layout(&mut tree, &renderer, &limits);
            assert_eq!(hidden.size(), node.size());
            let mut hidden_ids = Bounds(Default::default(), 0);
            footprint.as_widget_mut().operate(
                &mut tree,
                Layout::new(&hidden),
                &renderer,
                &mut hidden_ids,
            );
            assert!(bounds.1 > 0);
            assert_eq!(hidden_ids.1, 0);
            assert!(hidden_ids.0.is_empty());
        }
    }

    fn source(metadata: &crate::generated::ValidationImageMetadata) -> AtlasSource {
        AtlasSource {
            binding: (1, 2),
            frame: metadata.frame.clone(),
            content: metadata.contentidentity,
        }
    }
    fn pointer(metadata: &crate::generated::ValidationImageMetadata, x: f32, y: f32) -> AtlasInput {
        AtlasInput {
            source: source(metadata),
            kind: SurfaceGestureKind::Pointer,
            selected: hit(metadata, x, y),
            pressed: true,
        }
    }

    #[test]
    fn validation_workspace_pairs_metrics_with_six_selectable_samples_and_short_window_scroll() {
        use crate::generated::FeatureId;
        use crate::test_support::widgets::{pointer_event, renderer};
        use crate::view::shared::scroll::FindControl;
        use crate::view::workflow::{Composition, EditorScroll, Regions, work_padding};
        use crate::view_model::test_support;
        use iced::advanced::widget::{Id, Operation, operation};
        use iced::{Point, Size, mouse};

        let mut renderer = renderer();
        let model = test_support::bootstrapped();
        let settings = crate::view::settings::installed_settings_model();
        let mut metadata = test_support::validation_image_metadata();
        for sample in &mut metadata.samples {
            sample.available = true;
        }
        let extent = metadata.frame.extent.clone();
        let surface = test_support::physical_surface(test_support::physical_frame(
            crate::generated::presentation_source_session(metadata.frame.source.kind),
            metadata.frame.revision,
            1,
            extent.width,
            extent.height,
        ));
        let content = std::sync::Arc::new(presentation_surface::labels::ValidationContent::new(
            metadata,
        ));
        let page = FeatureId::Validate;
        for (width, height, paired) in [
            (1020.0, 800.0),
            (1500.0, 898.0),
            (2560.0, 1080.0),
            (1920.0, 440.0),
            (1920.0, 210.0),
        ]
        .into_iter()
        .flat_map(|(w, h)| [(w, h, false), (w, h, true)])
        {
            let mut component = Component::default();
            let center = Composition::new(page, width).center_width() - 2.0 * work_padding();
            let atlas = component.atlas(
                paired.then(|| (surface, content.clone())),
                &settings,
                Default::default(),
                &model,
            );
            let workspace = crate::studio::validation_workspace::view(
                center,
                height,
                ValidationImageMetadata::ATLAS_UNIT_WIDTH as f32,
                ValidationImageMetadata::ATLAS_UNIT_HEIGHT as f32,
                paired,
                if paired {
                    content.metadata.samples.len()
                } else {
                    0
                },
                false,
                crate::view::validate::results::view(&model),
                atlas,
                component.controls(&model),
            );
            let scroll = EditorScroll::default();
            let empty = || -> Element<'static, Message> { iced::widget::space().into() };
            let regions =
                Regions::new(page, empty(), workspace, empty(), empty(), empty(), &scroll);
            let mut ui = iced_runtime::UserInterface::build(
                regions.render(width, None),
                Size::new(width, height),
                Default::default(),
                &mut renderer,
            );
            let locate = |ui: &mut iced_runtime::UserInterface<'_, Message, _, _>,
                          renderer: &iced::Renderer,
                          id: &'static str| {
                let mut find = FindControl::new(id.into());
                ui.operate(renderer, &mut operation::black_box(&mut find));
                let operation::Outcome::Some(Some(bounds)) = find.finish() else {
                    panic!("missing validation control {id}");
                };
                bounds
            };
            let initial = locate(&mut ui, &renderer, ATLAS_ID);
            let table = locate(&mut ui, &renderer, "validate.results.table").target;
            let viewport = initial.named_clip("workflow.center.scroll").unwrap();
            let scale = initial.target.width / extent.width as f32;
            let work = locate(&mut ui, &renderer, "workflow.workspace").target;
            let inner = work.width - 2.0 * work_padding();
            assert!(
                (table.width - (inner - initial.target.width).min(571.0)).abs() < 1.0,
                "work={work:?} grid={:?} table={table:?}",
                initial.target
            );
            let margins = (inner - table.width - initial.target.width) / 2.0;
            assert!((table.x - work.x - work_padding() - margins).abs() < 1.0);
            assert!((initial.target.x - table.x - table.width).abs() < 1.0);
            assert!((initial.target.y - table.y).abs() < 1.0);
            assert!((initial.target.height - table.height).abs() < 1.0);
            let natural = center * 0.5 * extent.height as f32 / extent.width as f32;
            let expected = natural.min((height - 270.0).max(216.0));
            assert!((initial.target.height - expected).abs() < 1.0);
            if height >= 800.0 {
                for id in [
                    "validate.gt.group",
                    "validate.pred.group",
                    "validate.uncertainty",
                ] {
                    let group = locate(&mut ui, &renderer, id).target;
                    assert!(group.y >= initial.target.y + initial.target.height - 1.0);
                    assert!(
                        group.y + group.height <= viewport.y + viewport.height + 1.0,
                        "{group:?} outside {viewport:?}"
                    );
                }
            }
            assert!((initial.target.height - extent.height as f32 * scale).abs() < 0.01);
            if !paired {
                continue;
            }
            for (slot, sample) in content.metadata.samples.iter().enumerate() {
                let crop = &sample.crop;
                let x = (crop.x as f32 + crop.width as f32 * 0.5) * scale;
                let y = (crop.y as f32 + crop.height as f32 * 0.5) * scale;
                let offset = if height < 300.0 {
                    if slot >= 4 {
                        assert!(initial.target.y + y > viewport.y + viewport.height);
                    }
                    (initial.target.y + y - viewport.center_y()).max(0.0)
                } else {
                    assert!(
                        viewport.contains(Point::new(initial.target.x + x, initial.target.y + y))
                    );
                    0.0
                };
                ui.operate(
                    &renderer,
                    &mut operation::scrollable::scroll_to(
                        Id::new("workflow.center.scroll"),
                        operation::scrollable::AbsoluteOffset {
                            x: None,
                            y: Some(offset),
                        },
                    ),
                );
                let target = locate(&mut ui, &renderer, ATLAS_ID);
                let point = Point::new(target.target.x + x, target.target.y + y);
                assert!(target.target.contains(point) && viewport.contains(point));
                let cursor = mouse::Cursor::Available(point);
                let mut messages = Vec::new();
                let events =
                    [true, false].map(|pressed| (pointer_event(pressed, false, point), cursor));
                let _ = ui.update(
                    &iced::window::Headless,
                    &iced_runtime::core::shell::Waker::noop(),
                    &events,
                    cursor,
                    &mut renderer,
                    &mut messages,
                );
                let mut selections = messages
                    .into_iter()
                    .filter_map(|message| component.update(message));
                assert!(
                    matches!(selections.next(), Some(Message::Select(id)) if id == sample.identity)
                );
                assert!(selections.next().is_none());
            }
        }
    }

    #[test]
    fn held_target_selects_once_and_keeps_exact_paired_identity() {
        let metadata = crate::view_model::test_support::validation_image_metadata();
        let mut component = Component::default();
        component
            .atlas
            .get_mut()
            .synchronize(Some(source(&metadata)));
        assert!(
            matches!(component.update(Message::Atlas(pointer(&metadata, 10.0, 10.0))),
            Some(Message::Select(identity)) if identity == metadata.samples[0].identity)
        );
        for x in 11..200 {
            assert!(
                component
                    .update(Message::Atlas(pointer(&metadata, x as f32, 10.0)))
                    .is_none()
            );
        }
        assert!(
            matches!(component.update(Message::Atlas(pointer(&metadata, 300.0, 10.0))),
            Some(Message::Select(identity)) if identity == metadata.samples[1].identity)
        );
        assert!(
            component
                .update(Message::Atlas(pointer(&metadata, 310.0, 10.0)))
                .is_none()
        );
        for (x, y) in [
            (0.0, 200.0),
            (-1.0, 0.0),
            (512.0, 0.0),
            (0.0, 576.0),
            (f32::NAN, 0.0),
            (0.0, f32::INFINITY),
        ] {
            assert!(
                component
                    .update(Message::Atlas(pointer(&metadata, x, y)))
                    .is_none()
            );
        }
        assert!(
            component
                .update(Message::Atlas(pointer(&metadata, 310.0, 10.0)))
                .is_none()
        );
    }

    #[test]
    fn release_end_and_cancel_allow_a_later_press() {
        let metadata = crate::view_model::test_support::validation_image_metadata();
        for kind in [
            SurfaceGestureKind::Pointer,
            SurfaceGestureKind::End,
            SurfaceGestureKind::Cancel,
        ] {
            let mut state = AtlasInteraction::default();
            state.synchronize(Some(source(&metadata)));
            let input = pointer(&metadata, 10.0, 10.0);
            assert!(state.input(input.clone()).is_some());
            assert!(
                state
                    .input(AtlasInput {
                        kind,
                        pressed: false,
                        ..input.clone()
                    })
                    .is_none()
            );
            assert!(state.input(input).is_some());
        }
    }

    #[test]
    fn publications_preserve_the_hold_but_replaced_sources_reject_stale_callbacks() {
        let mut metadata = crate::view_model::test_support::validation_image_metadata();
        let mut state = AtlasInteraction::default();
        state.synchronize(Some(source(&metadata)));
        let old = pointer(&metadata, 10.0, 10.0);
        assert!(state.input(old.clone()).is_some());
        metadata.frame.revision += 1;
        state.synchronize(Some(source(&metadata)));
        assert!(
            state
                .input(AtlasInput {
                    kind: SurfaceGestureKind::Cancel,
                    ..old.clone()
                })
                .is_none()
        );
        assert!(state.input(pointer(&metadata, 10.0, 10.0)).is_none());
        assert!(
            state
                .input(AtlasInput {
                    selected: Some(metadata.samples[1].identity.clone()),
                    ..old.clone()
                })
                .is_none()
        );
        for sample in &mut metadata.samples {
            sample.identity.generation += 1;
        }
        metadata.contentidentity += 1;
        state.synchronize(Some(source(&metadata)));
        assert!(state.input(old).is_none());
        let current = pointer(&metadata, 10.0, 10.0);
        assert!(state.input(current.clone()).is_some());
        state.synchronize(None);
        assert!(state.input(current.clone()).is_none());
        state.synchronize(Some(source(&metadata)));
        assert!(state.input(current.clone()).is_some());
        let mut replacement = source(&metadata);
        replacement.binding.0 += 1;
        state.synchronize(Some(replacement.clone()));
        assert!(state.input(current.clone()).is_none());
        assert!(
            state
                .input(AtlasInput {
                    source: replacement,
                    ..current
                })
                .is_some()
        );
    }

    #[test]
    fn grid_hits_and_navigation_use_only_paired_retained_identities() {
        let mut metadata = crate::view_model::test_support::validation_image_metadata();
        metadata.frame.extent.width = 512;
        metadata.frame.extent.height = 576;
        assert_eq!(
            hit(&metadata, 255.0, 191.0),
            Some(metadata.samples[0].identity.clone())
        );
        assert_eq!(
            hit(&metadata, 256.0, 0.0),
            Some(metadata.samples[1].identity.clone())
        );
        assert!(hit(&metadata, 0.0, 192.0).is_none());
        assert!(hit(&metadata, 512.0, 0.0).is_none());
        for (x, y) in [
            (0.0, 576.0),
            (-1.0, 0.0),
            (f32::NAN, 20.0),
            (0.0, f32::INFINITY),
        ] {
            assert!(hit(&metadata, x, y).is_none());
        }
        metadata.samples[5].available = true;
        assert_eq!(
            hit(&metadata, 256.0, 384.0),
            Some(metadata.samples[5].identity.clone())
        );
        metadata.samples[5].available = false;
        metadata.selected = Some(metadata.samples[0].identity.clone());
        assert_eq!(
            neighbors(&metadata),
            (None, Some(metadata.samples[1].identity.clone()))
        );
        metadata.selected = Some(metadata.samples[1].identity.clone());
        assert_eq!(
            neighbors(&metadata),
            (Some(metadata.samples[0].identity.clone()), None)
        );
    }
}
