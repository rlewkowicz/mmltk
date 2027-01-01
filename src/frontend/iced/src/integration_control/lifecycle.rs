use crate::generated::FeatureId;
#[cfg(target_arch = "wasm32")]
use crate::integration_control::slider_drag_js;
use crate::integration_control::widget_ops::{AnnotationReveal, reveal_control};
use crate::integration_control::widget_ops::{click, wheel_number_input};
use crate::integration_control::{
    Driver, Phase, reporting, route_edit_available, settled_settings_snapshot, ui_scale_evidence,
    widget_ops,
};
use crate::message::Message as RootMessage;
use crate::view::train;
use crate::view_model::ApplicationModel;
use iced::widget::operation::RelativeOffset;
use iced::{Rectangle, Task};

/// Track reversal of the Coconut disclosure while it is still animating.
#[derive(Default)]
enum BenchmarkReversal {
    /// Wait for the panel to shrink enough to exercise hidden input.
    #[default]
    Closing,
    /// Check the panel grows again before full expansion.
    Reopening(
        /// Logical height captured during the interrupted collapse.
        f32,
    ),
    /// The reversal was observed and restoration was requested.
    Complete,
}

/// Mutable observations owned by this scenario or mechanism.
pub(super) struct State {
    /// Dataset presentation observations and local fixture input state.
    pub(super) presentation: super::dataset_presentation::State,
    /// Draft number saved before testing stepper edges and wheel input.
    spinner_baseline: f64,
    /// Frame counter visibility to restore after the settings test.
    show_fps_baseline: bool,
    /// Original benchmark override used to restore training preferences.
    benchmark_baseline: bool,
    /// Saved dataset and validation choices underlying the benchmark sequence.
    benchmark_selection: Option<crate::generated::BenchmarkDatasetSelection>,
    /// Dialog snapshot used to detect unintended Browse activation.
    benchmark_dialog: Option<crate::generated::FileDialogSnapshot>,
    /// Dataset source path expected to survive the guarded Browse click.
    benchmark_source: String,
    /// Initial augmentation, perceptual training and compile downscaling flags.
    perceptual_baseline: [bool; 3],
    /// Snapshot version before the current settings interaction.
    settings_revision: u64,
    /// Expected numeric result of the pending text replacement.
    numeric_target: f64,
    /// Character count to select in the original numeric text.
    numeric_selection_length: usize,
    /// Desired supervision flag after toggling denoising.
    denoising_target: bool,
    /// Applied UI scale saved for restoration after dragging.
    ui_scale_baseline: f32,
    /// First distinct draft scale observed during the drag.
    ui_scale_first: Option<f32>,
    /// Up to six action identities with verified inactive pixels.
    primary_pixels: std::collections::BTreeSet<String>,
    /// Interrupted compile identity that a replacement attempt must exceed.
    cancelled_generation: u64,
    /// Position in the four-step compile viewport exercise.
    compile_resize_step: u8,
    /// Whether a resize has been initiated and still needs verification.
    compile_resize_pending: bool,
    /// Current resampling or letterbox option in the compile sequence.
    compile_method_step: usize,
    /// Prevent repeating presentation fixtures before the real compile.
    fixtures_complete: bool,
    /// Expected notice identity used to target Copy and Dismiss.
    status_notice: u64,
    /// Select staged status interactions instead of the ordinary notice check.
    status_fixture: bool,
    /// Choice already revealed for the current benchmark measurement.
    benchmark_prepared: Option<usize>,
    /// Reference layout before the Coconut section starts collapsing.
    benchmark_frame: Option<super::dataset_presentation::Frame>,
    /// Progress through the animated close and reopen sequence.
    benchmark_reversal: BenchmarkReversal,
}
impl Default for State {
    /// Start lifecycle checks with no collected measurements or cancelled compile.
    fn default() -> Self {
        Self {
            presentation: super::dataset_presentation::State::default(),
            spinner_baseline: 0.0,
            show_fps_baseline: false,
            benchmark_baseline: false,
            benchmark_selection: None,
            benchmark_dialog: None,
            benchmark_source: String::new(),
            perceptual_baseline: [false; 3],
            settings_revision: 0,
            numeric_target: 0.0,
            numeric_selection_length: 0,
            denoising_target: false,
            ui_scale_baseline: 1.0,
            ui_scale_first: None,
            primary_pixels: std::collections::BTreeSet::new(),
            cancelled_generation: 0,
            compile_resize_step: 0,
            compile_resize_pending: false,
            compile_method_step: 0,
            fixtures_complete: false,
            status_notice: 0,
            status_fixture: false,
            benchmark_prepared: None,
            benchmark_frame: None,
            benchmark_reversal: BenchmarkReversal::default(),
        }
    }
}

impl State {
    /// Return the resampling or letterbox control for the current method step.
    fn compile_resize_control(&self) -> &'static str {
        [
            "train.dataset.resampling.torch",
            "train.dataset.resampling.torch_antialias",
            "train.dataset.resampling.native",
            COMPILE_LETTERBOX,
        ][self.compile_method_step]
    }
    /// Derive the intended control, override flag and selection from the captured benchmark
    /// baseline.
    fn benchmark_choice(
        &self,
        index: usize,
    ) -> (
        &'static str,
        bool,
        crate::generated::BenchmarkDatasetSelection,
    ) {
        use crate::generated::{
            BenchmarkDatasetVariant as Dataset, CoconutValidation as Validation,
        };
        let mut selection = self
            .benchmark_selection
            .as_ref()
            .expect("benchmark baseline captured")
            .clone();
        let mut enabled = true;
        let control = match index {
            0 => BENCHMARK_OVERRIDE,
            1 => {
                selection.dataset = Dataset::Coconut;
                train::BENCHMARK_COCONUT_ID
            }
            2 => {
                selection.dataset = Dataset::Coconut;
                selection.validation = Validation::Stock;
                train::STOCK_VALIDATION_ID
            }
            3 => {
                selection.dataset = Dataset::Coconut;
                selection.validation = Validation::CoconutStock;
                train::COCONUT_STOCK_ID
            }
            4 => {
                selection.dataset = Dataset::Coconut;
                selection.validation = Validation::Coconut;
                train::COCONUT_VALIDATION_ID
            }
            5 => {
                selection.dataset = Dataset::CocoCustom;
                selection.validation = Validation::Coconut;
                train::BENCHMARK_CUSTOM_ID
            }
            6 => {
                selection.dataset = Dataset::Coconut;
                selection.validation = Validation::Coconut;
                train::BENCHMARK_COCONUT_ID
            }
            7 => {
                selection.dataset = Dataset::Coconut;
                selection.validation = Validation::Coconut;
                DATASET_BROWSE
            }
            8 => {
                selection.dataset = Dataset::Coconut;
                match selection.validation {
                    Validation::Coconut => train::COCONUT_VALIDATION_ID,
                    Validation::Stock => train::STOCK_VALIDATION_ID,
                    Validation::CoconutStock => train::COCONUT_STOCK_ID,
                }
            }
            9 => match selection.dataset {
                Dataset::Coco => train::BENCHMARK_COCO_ID,
                Dataset::CocoCustom => train::BENCHMARK_CUSTOM_ID,
                Dataset::Coconut => train::BENCHMARK_COCONUT_ID,
            },
            10 => {
                enabled = self.benchmark_baseline;
                BENCHMARK_OVERRIDE
            }
            _ => {
                enabled = false;
                BENCHMARK_OVERRIDE
            }
        };
        (control, enabled, selection)
    }

    /// Reverse a partial Coconut collapse and verify growth before restoring the custom recipe.
    fn reverse_benchmark(
        &mut self,
        driver: &mut Driver,
        settings: &crate::view::settings::SettingsModel,
    ) -> bool {
        use crate::generated::BenchmarkDatasetVariant as Dataset;
        if matches!(self.benchmark_reversal, BenchmarkReversal::Complete) {
            return true;
        }
        let Some(frame) = self
            .presentation
            .frame
            .as_ref()
            .filter(|frame| frame.key == 6)
        else {
            return false;
        };
        let Some(baseline) = self.benchmark_frame.as_ref() else {
            return false;
        };
        let Some(full) = baseline.row("train.dataset.coconut_options") else {
            return false;
        };
        let height = frame
            .row("train.dataset.coconut_options")
            .map_or(0.0, |row| row.bounds.height);
        let Some(draft) = settings.draft.as_ref() else {
            return false;
        };
        let dataset = draft.workflows.train.benchmarkselection.dataset;
        match self.benchmark_reversal {
            BenchmarkReversal::Closing
                if dataset == Dataset::CocoCustom
                    && height > 0.0
                    && height < full.bounds.height =>
            {
                let (Some(hidden), Some(recipe)) = (
                    baseline.row(train::RECOVER_DROPPED_MASKS_ID),
                    frame.row(train::BENCHMARK_COCONUT_ID),
                ) else {
                    return false;
                };
                if !click(hidden.bounds * driver.input_scale) {
                    driver.fail("Hidden Coconut control pointer dispatch failed");
                    return false;
                }
                reporting::record!(
                    "integration.dataset_hidden_input",
                    train::RECOVER_DROPPED_MASKS_ID,
                    "real-click-during-collapse",
                    [5.0, 1.0, 0.0, 0.0],
                );
                if !click(recipe.bounds * driver.input_scale) {
                    driver.fail("Coconut reversal click failed");
                    return false;
                }
                self.benchmark_reversal = BenchmarkReversal::Reopening(height);
            }
            BenchmarkReversal::Reopening(closing)
                if dataset == Dataset::Coconut
                    && height > closing
                    && height < full.bounds.height =>
            {
                let Some(recipe) = frame.row(train::BENCHMARK_CUSTOM_ID) else {
                    return false;
                };
                reporting::record!(
                    "integration.dataset_reversal",
                    "train.dataset.coconut_options",
                    "actual-draw",
                    [
                        full.bounds.height.into(),
                        closing.into(),
                        height.into(),
                        1.0,
                    ],
                );
                if !click(recipe.bounds * driver.input_scale) {
                    driver.fail("Coconut reversal restoration click failed");
                    return false;
                }
                self.benchmark_reversal = BenchmarkReversal::Complete;
            }
            _ => {}
        }
        false
    }

    /// Remember an observed inactive action while space remains in the page sample set.
    pub(super) fn primary_action_pixels(&mut self, control: &str, active: bool) {
        if !active && self.primary_pixels.len() < 6 {
            self.primary_pixels.insert(control.to_owned());
        }
    }

    /// Choose the Train model inspection, next ordinary page or return to Train.
    fn after_page(page: FeatureId) -> Phase {
        if page == FeatureId::Train {
            Phase::TrainModelCard
        } else {
            crate::view::workflow::Composition::new(page, 0.0)
                .next_ordinary_page()
                .map_or(Phase::ReturnTrain, Phase::PageNavigation)
        }
    }

    /// Prepare a distinct permitted replacement and reveal the corresponding editor or fail.
    pub(super) fn begin_advanced_numeric_edit(
        &mut self,
        driver: &mut Driver,
        widgets: &mut widget_ops::RevealState,
        model: &ApplicationModel,
        settings: &crate::view::settings::SettingsModel,
        index: usize,
    ) -> Task<RootMessage> {
        let Some((target, replacement, selection_length)) = numeric_edit_target(settings, index)
        else {
            return driver
                .fail_task("representative numeric field has no generated-valid alternate value");
        };
        self.numeric_target = target;
        widgets.replace_numeric_value(replacement);
        self.numeric_selection_length = selection_length;
        self.settings_revision = model
            .settings_snapshot
            .as_ref()
            .map_or(0, |snapshot| snapshot.revision);
        driver.phase = Phase::AdvancedNumericEdit(index);
        widgets.arm_revealed(driver, advanced_field_id(index))
    }
    /// Advance the application setup, navigation, settings and compilation exercises.
    pub(super) fn advance_lifecycle(
        &mut self,
        driver: &mut Driver,
        widgets: &mut widget_ops::RevealState,
        model: &ApplicationModel,
        settings: &crate::view::settings::SettingsModel,
        applied_scale: f32,
        active: FeatureId,
    ) -> Task<RootMessage> {
        match driver.phase.clone() {
            Phase::SettingsOpen => widgets.arm(driver, "navigation.settings"),
            Phase::AwaitSettings if settings.open => {
                driver.phase = Phase::SettingsModal;
                widgets.arm(driver, SETTINGS_MODAL)
            }
            Phase::SettingsModal => widgets.arm(driver, SETTINGS_MODAL),
            Phase::SettingsGroup(index) => widgets.arm(driver, SETTINGS_GROUPS[index]),
            Phase::SettingsScaleDrag => {
                self.ui_scale_baseline = applied_scale;
                self.ui_scale_first = None;
                self.settings_revision = model
                    .settings_snapshot
                    .as_ref()
                    .map_or(0, |snapshot| snapshot.revision);
                widgets.arm_revealed(driver, SETTINGS_SCALE_TRACK)
            }
            Phase::AwaitSettingsScaleDrag => {
                let current = some_or_wait!(settings.draft.as_ref().map(|draft| draft.ui.uiscale));
                if same_numeric_value(f64::from(current), f64::from(self.ui_scale_baseline)) {
                    return Task::none();
                }
                if !same_numeric_value(f64::from(applied_scale), f64::from(self.ui_scale_baseline))
                {
                    return driver.fail_task("UI scale changed before the pointer was released");
                }
                if self.ui_scale_first.is_none() {
                    self.ui_scale_first = Some(current);
                    reporting::record!(
                        "integration.ui_scale_drag",
                        SETTINGS_NUMERIC_CONTROLS[0],
                        "first-position",
                        [
                            f64::from(self.ui_scale_baseline),
                            f64::from(current),
                            f64::from(applied_scale),
                            1.0,
                        ],
                    );
                    return Task::none();
                }
                if self
                    .ui_scale_first
                    .is_some_and(|first| same_numeric_value(f64::from(first), f64::from(current)))
                {
                    return Task::none();
                }
                if current <= 0.85 {
                    return driver.fail_task("UI-scale drag did not move the draft beyond 0.85");
                }
                reporting::record!(
                    "integration.ui_scale_drag",
                    SETTINGS_NUMERIC_CONTROLS[0],
                    "second-position",
                    [
                        f64::from(self.ui_scale_baseline),
                        f64::from(current),
                        f64::from(applied_scale),
                        2.0,
                    ],
                );
                driver.phase = Phase::AwaitSettingsScaleRelease;
                Task::none()
            }
            Phase::AwaitSettingsScaleRelease => {
                let current = some_or_wait!(settings.draft.as_ref().map(|draft| draft.ui.uiscale));
                if !same_numeric_value(f64::from(applied_scale), f64::from(current)) {
                    return Task::none();
                }
                driver.phase = Phase::AwaitSettingsScaleSnapshot;
                Task::none()
            }
            Phase::AwaitSettingsScaleSnapshot
                if settled_settings_snapshot(model, settings, self.settings_revision)
                    .is_some_and(|snapshot| {
                        snapshot.settingsstate.ui.uiscale > 0.85
                            && same_numeric_value(
                                f64::from(snapshot.settingsstate.ui.uiscale),
                                f64::from(applied_scale),
                            )
                    }) =>
            {
                reporting::record!(
                    "integration.ui_scale_drag",
                    SETTINGS_NUMERIC_CONTROLS[0],
                    "released-and-settled",
                    ui_scale_evidence(model, settings, self.ui_scale_baseline, applied_scale),
                );
                self.settings_revision = model
                    .settings_snapshot
                    .as_ref()
                    .map_or(self.settings_revision, |snapshot| snapshot.revision);
                driver.phase = Phase::AwaitSettingsScaleRestoreDraft;
                Task::done(RootMessage::Settings(
                    crate::view::settings::Message::UiScaleChanged(self.ui_scale_baseline),
                ))
            }
            Phase::AwaitSettingsScaleRestoreDraft
                if settings.draft.as_ref().is_some_and(|draft| {
                    same_numeric_value(
                        f64::from(draft.ui.uiscale),
                        f64::from(self.ui_scale_baseline),
                    )
                }) =>
            {
                driver.phase = Phase::AwaitSettingsScaleRestored;
                Task::done(RootMessage::Settings(
                    crate::view::settings::Message::UiScaleReleased,
                ))
            }
            Phase::AwaitSettingsScaleRestored
                if same_numeric_value(
                    f64::from(applied_scale),
                    f64::from(self.ui_scale_baseline),
                ) && settled_settings_snapshot(model, settings, self.settings_revision)
                    .is_some_and(|snapshot| {
                        same_numeric_value(
                            f64::from(snapshot.settingsstate.ui.uiscale),
                            f64::from(self.ui_scale_baseline),
                        )
                    }) =>
            {
                reporting::record!(
                    "integration.ui_scale_restored",
                    SETTINGS_NUMERIC_CONTROLS[0],
                    "baseline",
                    ui_scale_evidence(model, settings, self.ui_scale_baseline, applied_scale),
                );
                driver.phase = Phase::SettingsShowFps;
                widgets.arm(driver, SETTINGS_SHOW_FPS)
            }
            Phase::SettingsShowFps => {
                self.show_fps_baseline = settings
                    .draft
                    .as_ref()
                    .is_some_and(|draft| draft.ui.showworkspaceperformance);
                self.settings_revision = model
                    .settings_snapshot
                    .as_ref()
                    .map_or(0, |snapshot| snapshot.revision);
                widgets.arm(driver, SETTINGS_SHOW_FPS)
            }
            Phase::AwaitSettingsShowFps
                if settings.draft.as_ref().is_some_and(|draft| {
                    draft.ui.showworkspaceperformance != self.show_fps_baseline
                }) =>
            {
                driver.phase = Phase::AwaitSettingsShowFpsChangedSnapshot;
                Task::none()
            }
            Phase::AwaitSettingsShowFpsChangedSnapshot
                if settled_settings_snapshot(model, settings, self.settings_revision)
                    .is_some_and(|snapshot| {
                        snapshot.settingsstate.ui.showworkspaceperformance != self.show_fps_baseline
                    }) =>
            {
                self.settings_revision = model
                    .settings_snapshot
                    .as_ref()
                    .map_or(self.settings_revision, |snapshot| snapshot.revision);
                driver.phase = Phase::SettingsRestoreShowFps;
                widgets.arm(driver, SETTINGS_SHOW_FPS)
            }
            Phase::SettingsRestoreShowFps => widgets.arm(driver, SETTINGS_SHOW_FPS),
            Phase::AwaitSettingsShowFpsRestored
                if settings.draft.as_ref().is_some_and(|draft| {
                    draft.ui.showworkspaceperformance == self.show_fps_baseline
                }) =>
            {
                driver.phase = Phase::AwaitSettingsShowFpsSnapshot;
                Task::none()
            }
            Phase::AwaitSettingsShowFpsSnapshot
                if settled_settings_snapshot(model, settings, self.settings_revision)
                    .is_some_and(|snapshot| {
                        snapshot.settingsstate.ui.showworkspaceperformance == self.show_fps_baseline
                    }) =>
            {
                reporting::record!(
                    "integration.show_fps",
                    SETTINGS_SHOW_FPS,
                    "round-trip",
                    [
                        1.0,
                        1.0,
                        self.settings_revision as f64,
                        model
                            .settings_snapshot
                            .as_ref()
                            .map_or(0.0, |snapshot| snapshot.revision as f64),
                    ],
                );
                driver.phase = Phase::SettingsNumeric { index: 0, part: 0 };
                widgets.arm(driver, settings_numeric_id(0, 0))
            }
            Phase::SettingsNumeric { index, part } => {
                widgets.arm(driver, settings_numeric_id(index, part))
            }
            Phase::SettingsFooter => widgets.arm(driver, SETTINGS_FOOTER),
            Phase::SettingsReset => widgets.arm(driver, SETTINGS_RESET),
            Phase::SettingsClose => widgets.arm(driver, SETTINGS_CLOSE),
            Phase::AwaitSettingsClosed if !settings.open => {
                driver.phase = Phase::TrainNavigation;
                widgets.arm(driver, crate::view::navigation::stable_id(FeatureId::Train))
            }
            Phase::TrainNavigation => {
                widgets.arm(driver, crate::view::navigation::stable_id(FeatureId::Train))
            }
            Phase::AwaitTrain if active == FeatureId::Train => {
                if !driver.viewer_scenario.is_empty() {
                    return driver.advance_to(Phase::CompileOptionsVisible { clicked: false });
                }
                driver.phase = Phase::PageRegion {
                    page: FeatureId::Train,
                    index: 0,
                };
                widgets.arm(driver, region_id(FeatureId::Train, 0))
            }
            Phase::PageNavigation(page) if route_edit_available(model, settings) => {
                widgets.arm(driver, crate::view::navigation::stable_id(page))
            }
            Phase::AwaitPage(page) if active == page => {
                driver.phase = Phase::PageRegion { page, index: 0 };
                widgets.arm(driver, region_id(page, 0))
            }
            Phase::PageRegion { page, index } => widgets.arm(driver, region_id(page, index)),
            Phase::PagePrimary(page) | Phase::AwaitPagePrimary(page)
                if !crate::integration_control::reporting_enabled()
                    || self.primary_pixels.contains(
                        crate::view::workflow::Composition::new(page, 0.0)
                            .stable_id(crate::view::workflow::Region::PrimaryAction),
                    ) =>
            {
                driver.advance_to(Self::after_page(page))
            }
            Phase::PagePrimary(page) if widgets.begin_location() => reveal_control(
                crate::view::workflow::Composition::new(page, 0.0)
                    .stable_id(crate::view::workflow::Region::PrimaryAction)
                    .to_owned(),
                driver.generation,
                AnnotationReveal::Control,
            ),
            Phase::TrainModelCard => widgets.arm(driver, TRAIN_MODEL_CARD),
            Phase::TrainModelPart(index) => widgets.arm(driver, TRAIN_MODEL_PARTS[index]),
            Phase::TrainModelProgress => widgets.arm(driver, TRAIN_MODEL_PROGRESS),
            Phase::ReturnTrain if route_edit_available(model, settings) => {
                widgets.arm(driver, crate::view::navigation::stable_id(FeatureId::Train))
            }
            Phase::AwaitReturnTrain if active == FeatureId::Train => {
                driver.phase = Phase::AdvancedField(0);
                reporting::record!(
                    "integration.phase",
                    &advanced_field_id(0),
                    "advanced-field-0",
                    [0.0; 4],
                );
                widgets.arm_revealed(driver, advanced_field_id(0))
            }
            Phase::AdvancedField(index) => {
                if index == 2 || index == 4 {
                    self.spinner_baseline = advanced_control_value(settings, index, 0.0);
                }
                widgets.arm(driver, advanced_field_id(index))
            }
            Phase::AdvancedSpinnerEdge { index, .. } => {
                widgets.arm(driver, advanced_field_id(index))
            }
            Phase::AdvancedSpinnerWheel(index) => widgets.arm(driver, advanced_field_id(index)),
            Phase::AdvancedSpinnerVerify { index, upper } => {
                let value = advanced_control_value(settings, index, self.spinner_baseline);
                if value != self.spinner_baseline {
                    return driver
                        .fail_task("numeric edge exposed an increment or decrement hit target");
                }
                if upper {
                    driver.phase = Phase::AdvancedSpinnerEdge {
                        index,
                        upper: false,
                    };
                    widgets.arm(driver, advanced_field_id(index))
                } else {
                    driver.phase = Phase::AdvancedSpinnerWheel(index);
                    widgets.arm(driver, advanced_field_id(index))
                }
            }
            Phase::AdvancedSpinnerWheelVerify(index) => {
                let value = advanced_control_value(settings, index, self.spinner_baseline);
                if value != self.spinner_baseline {
                    return driver.fail_task("numeric field allowed wheel mutation");
                }
                reporting::record!(
                    "integration.spinnerless",
                    &advanced_field_id(index),
                    if index == 2 {
                        "integer-upper-lower-edges"
                    } else {
                        "floating-upper-lower-edges"
                    },
                    [value, 1.0, 1.0, 1.0],
                );
                self.begin_advanced_numeric_edit(driver, widgets, model, settings, index)
            }
            Phase::AdvancedNumericEdit(index) => widgets.arm(driver, advanced_field_id(index)),
            Phase::AwaitAdvancedNumericDraft(index)
                if same_numeric_value(
                    advanced_control_value(settings, index, f64::NAN),
                    self.numeric_target,
                ) =>
            {
                driver.phase = Phase::AwaitAdvancedNumericSnapshot(index);
                Task::none()
            }
            Phase::AwaitAdvancedNumericSnapshot(index)
                if settled_settings_snapshot(model, settings, self.settings_revision)
                    .is_some_and(|_| {
                        advanced_snapshot_value(model, index)
                            .is_some_and(|value| same_numeric_value(value, self.numeric_target))
                    }) =>
            {
                reporting::record!(
                    "integration.advanced_edit",
                    &advanced_field_id(index),
                    if index == 2 { "integer" } else { "floating" },
                    [
                        self.numeric_target,
                        self.settings_revision as f64,
                        model
                            .settings_snapshot
                            .as_ref()
                            .map_or(0.0, |snapshot| snapshot.revision as f64),
                        1.0,
                    ],
                );
                driver.phase = Phase::AdvancedField(index + 1);
                widgets.arm(driver, advanced_field_id(index + 1))
            }
            Phase::AdvancedAssignment => {
                self.settings_revision = model
                    .settings_snapshot
                    .as_ref()
                    .map_or(0, |snapshot| snapshot.revision);
                widgets.arm_revealed(driver, train::MATCH_FREE_ASSIGNMENT_ID)
            }
            Phase::AwaitAdvancedAssignmentDraft
                if settings.draft.as_ref().is_some_and(|draft| {
                    draft.workflows.train.request.trainingsupervision.assignment
                        == crate::generated::TrainAssignmentKind::MatchFree
                }) =>
            {
                driver.phase = Phase::AwaitAdvancedAssignmentSnapshot;
                Task::none()
            }
            Phase::AwaitAdvancedAssignmentSnapshot
                if settled_settings_snapshot(model, settings, self.settings_revision)
                    .is_some_and(|snapshot| {
                        snapshot
                            .settingsstate
                            .workflows
                            .train
                            .request
                            .trainingsupervision
                            .assignment
                            == crate::generated::TrainAssignmentKind::MatchFree
                    }) =>
            {
                driver.phase = Phase::AdvancedMatchFree(0);
                widgets.arm(driver, match_free_field_id(0))
            }
            Phase::AdvancedMatchFree(index) => widgets.arm(driver, match_free_field_id(index)),
            Phase::AdvancedDenoisingToggle => {
                self.denoising_target = settings.draft.as_ref().is_none_or(|draft| {
                    !draft
                        .workflows
                        .train
                        .request
                        .trainingsupervision
                        .denoising
                        .enabled
                });
                self.settings_revision = model
                    .settings_snapshot
                    .as_ref()
                    .map_or(0, |snapshot| snapshot.revision);
                widgets.arm_revealed(driver,
                    crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisingenabled()
                        .stable_field_id
                        .to_string(),
                )
            }
            Phase::AwaitAdvancedDenoisingDraft
                if settings.draft.as_ref().is_some_and(|draft| {
                    draft
                        .workflows
                        .train
                        .request
                        .trainingsupervision
                        .denoising
                        .enabled
                        == self.denoising_target
                }) =>
            {
                driver.phase = Phase::AwaitAdvancedDenoisingSnapshot;
                Task::none()
            }
            Phase::AwaitAdvancedDenoisingSnapshot
                if settled_settings_snapshot(model, settings, self.settings_revision)
                    .is_some_and(|snapshot| {
                        snapshot
                            .settingsstate
                            .workflows
                            .train
                            .request
                            .trainingsupervision
                            .denoising
                            .enabled
                            == self.denoising_target
                    }) =>
            {
                if self.denoising_target {
                    driver.phase = Phase::AdvancedDenoising(0);
                    widgets.arm(driver, denoising_field_id(0))
                } else {
                    driver.phase = Phase::AdvancedDenoisingToggle;
                    Task::none()
                }
            }
            Phase::AdvancedDenoising(index) => widgets.arm(driver, denoising_field_id(index)),
            // Capture the expanded panel and every field without intervening
            // scrolling or settings changes so their coordinates are comparable.
            Phase::AdvancedLayout(index) => widgets.arm(driver, advanced_layout_field(index).0),
            Phase::TriggerError => {
                driver.phase = Phase::AwaitStatusNotice;
                // Reject an inactive operation through the ordinary UI handler.
                // Start can first acquire a model and depends on external assets.
                Task::done(RootMessage::Workspace(crate::view::router::Message::Train(
                    train::Message::TrainingStopRequested,
                )))
            }
            Phase::AwaitStatusNotice if !model.notices.is_empty() => {
                let Some(id) = super::status::expected_initial(model, self.status_fixture) else {
                    return driver.fail_task(
                        "Status initial notice did not match its exact expected source and detail",
                    );
                };
                self.status_notice = id.0;
                driver.phase = Phase::StatusTrigger;
                // The long-notice exercise measures the mounted remote
                // controls behind Status. Expand the disclosure before
                // opening the overlay, while page input is still available.
                if self.status_fixture {
                    widgets.arm_disclosed(
                        driver,
                        "train.offers.find",
                        "train.card.remote",
                        crate::view::status::TRIGGER_ID,
                    )
                } else {
                    widgets.arm(driver, crate::view::status::TRIGGER_ID)
                }
            }
            Phase::StatusTrigger => widgets.arm(driver, crate::view::status::TRIGGER_ID),
            Phase::StatusPanel => widgets.arm(driver, STATUS_PANEL),
            Phase::StatusCopy => widgets.arm(driver, format!("status.{}.copy", self.status_notice)),
            Phase::AwaitStatusCopy | Phase::AwaitStatusClipboard => Task::none(),
            Phase::StatusDismiss => {
                widgets.arm(driver, format!("status.{}.dismiss", self.status_notice))
            }
            Phase::AwaitStatusDismissed if model.notices.is_empty() => {
                reporting::record!(
                    "integration.status.notice",
                    STATUS_PANEL,
                    "removed",
                    [self.status_notice as f64, 0.0, 0.0, 0.0],
                );
                reporting::record!(
                    "integration.status",
                    STATUS_PANEL,
                    "copy-and-dismiss",
                    [1.0, 1.0, 1.0, 0.0],
                );
                if !self.status_fixture {
                    self.status_fixture = true;
                    driver.phase = Phase::StatusFixtureBegin;
                } else {
                    driver.phase = Phase::StatusFixtureEnd;
                }
                Task::done(RootMessage::Integration(super::Message::Advance))
            }
            Phase::TrainCard => widgets.arm_scrolled(driver, TRAIN_CARD, RelativeOffset::START),
            Phase::CompileOptions => {
                widgets.arm_scrolled(driver, train::dataset::OPTIONS_ID, RelativeOffset::START)
            }
            Phase::CompileOptionsVisible { clicked } => {
                if !widgets.begin_location() {
                    return Task::none();
                }
                // The upper path fields appear before the lower dimensions
                // during disclosure. Wait for the last required setup field.
                let measurement =
                    widget_ops::locate(COMPILE_DIMENSIONS.to_owned(), driver.generation);
                if clicked {
                    measurement.then(widget_ops::after_presentation)
                } else {
                    measurement
                }
            }
            Phase::DatasetBrowse => widgets.arm(driver, DATASET_BROWSE),
            Phase::BenchmarkOverride => {
                if let Some(draft) = &settings.draft {
                    self.benchmark_selection =
                        Some(draft.workflows.train.benchmarkselection.clone());
                }
                self.benchmark_baseline = settings
                    .draft
                    .as_ref()
                    .is_some_and(|draft| draft.workflows.train.compilebenchmarkdatasetoverride);
                self.settings_revision = model
                    .settings_snapshot
                    .as_ref()
                    .map_or(0, |snapshot| snapshot.revision);
                widgets.arm_revealed(driver, BENCHMARK_OVERRIDE)
            }
            Phase::AwaitBenchmarkOverride
                if settings.draft.as_ref().is_some_and(|draft| {
                    draft.workflows.train.compilebenchmarkdatasetoverride != self.benchmark_baseline
                }) =>
            {
                driver.phase = Phase::AwaitBenchmarkChangedSnapshot;
                Task::none()
            }
            Phase::AwaitBenchmarkChangedSnapshot
                if settled_settings_snapshot(model, settings, self.settings_revision)
                    .is_some_and(|snapshot| {
                        snapshot
                            .settingsstate
                            .workflows
                            .train
                            .compilebenchmarkdatasetoverride
                            != self.benchmark_baseline
                    }) =>
            {
                self.settings_revision = model
                    .settings_snapshot
                    .as_ref()
                    .map_or(self.settings_revision, |snapshot| snapshot.revision);
                driver.phase = Phase::BenchmarkRestore;
                widgets.arm(driver, BENCHMARK_OVERRIDE)
            }
            Phase::BenchmarkRestore => widgets.arm(driver, BENCHMARK_OVERRIDE),
            Phase::AwaitBenchmarkRestored
                if settings.draft.as_ref().is_some_and(|draft| {
                    draft.workflows.train.compilebenchmarkdatasetoverride == self.benchmark_baseline
                }) =>
            {
                driver.phase = Phase::AwaitBenchmarkSnapshot;
                Task::none()
            }
            Phase::AwaitBenchmarkSnapshot
                if settled_settings_snapshot(model, settings, self.settings_revision)
                    .is_some_and(|snapshot| {
                        snapshot
                            .settingsstate
                            .workflows
                            .train
                            .compilebenchmarkdatasetoverride
                            == self.benchmark_baseline
                    }) =>
            {
                reporting::record!(
                    "integration.benchmark_override",
                    BENCHMARK_OVERRIDE,
                    "round-trip",
                    [
                        1.0,
                        1.0,
                        self.settings_revision as f64,
                        model
                            .settings_snapshot
                            .as_ref()
                            .map_or(0.0, |snapshot| snapshot.revision as f64),
                    ],
                );
                reporting::record!(
                    "integration.benchmark_baseline",
                    BENCHMARK_OVERRIDE,
                    "native-settled",
                    [
                        self.benchmark_baseline as u8 as f64,
                        self.benchmark_selection.as_ref().unwrap().dataset as u8 as f64,
                        self.benchmark_selection.as_ref().unwrap().validation as u8 as f64,
                        model.settings_snapshot.as_ref().unwrap().revision as f64,
                    ],
                );
                driver.advance_to(Phase::BenchmarkChoice(0))
            }
            Phase::BenchmarkChoice(index) => {
                if super::reporting_enabled() {
                    if self.benchmark_prepared != Some(index) {
                        self.benchmark_prepared = Some(index);
                        let reveal = match index {
                            2 => "train.dataset.validation.stock.description",
                            3 => "train.dataset.validation.coconut_stock.description",
                            4 => "train.dataset.validation.coconut.description",
                            _ => self.benchmark_choice(index).0,
                        };
                        return widget_ops::scroll_control_into_view(
                            reveal.to_owned(),
                            AnnotationReveal::Control,
                        )
                        .chain(driver.advance_to(Phase::BenchmarkChoice(index)));
                    }
                    if !self
                        .presentation
                        .frame
                        .as_ref()
                        .is_some_and(|frame| frame.key == index as u16 + 20)
                    {
                        return Task::none();
                    }
                    self.benchmark_frame = self.presentation.frame.clone();
                }
                let snapshot = some_or_wait!(
                    model
                        .settings_snapshot
                        .as_ref()
                        .filter(|_| !settings.has_local_edits())
                );
                self.settings_revision = snapshot.revision;
                if index == 7 {
                    self.benchmark_dialog = model.file_dialog.clone();
                    self.benchmark_source = snapshot
                        .settingsstate
                        .workflows
                        .train
                        .datasetsourcedir
                        .clone();
                }
                let (control, enabled, _) = self.benchmark_choice(index);
                // Parent states already matching need no synthetic toggle. Radio no-ops still receive input.
                if control == BENCHMARK_OVERRIDE
                    && snapshot
                        .settingsstate
                        .workflows
                        .train
                        .compilebenchmarkdatasetoverride
                        == enabled
                {
                    return driver.advance_to(Phase::AwaitBenchmarkChoice(index));
                }
                if super::reporting_enabled() {
                    widgets.arm(driver, control)
                } else {
                    widget_ops::scroll_control_into_view(
                        control.to_owned(),
                        AnnotationReveal::Control,
                    )
                    .chain(widgets.arm(driver, control))
                }
            }
            Phase::AwaitBenchmarkChoice(index) => {
                if super::reporting_enabled() {
                    // Reverse the local disclosure before waiting for the
                    // debounced native setting. Then complete the ordinary
                    // native-settled choice, including retained recovery policy.
                    if index == 5 && !self.reverse_benchmark(driver, settings) {
                        return Task::none();
                    }
                    if !self.presentation.settled(index as u16 + 1) {
                        return Task::none();
                    }
                }
                if (index == 11 || (1..=4).contains(&index))
                    && super::reporting_enabled()
                    && self.presentation.pixels != Some(index as u16 + 1)
                {
                    return Task::none();
                }
                let snapshot = some_or_wait!(model.settings_snapshot.as_ref().filter(|snapshot| {
                    snapshot.revision >= self.settings_revision && !settings.has_local_edits()
                }));
                let (control, enabled, selection) = self.benchmark_choice(index);
                let train = &snapshot.settingsstate.workflows.train;
                if train.compilebenchmarkdatasetoverride != enabled
                    || train.benchmarkselection != selection
                {
                    return Task::none();
                }
                reporting::record!(
                    "integration.benchmark_choice",
                    control,
                    "native-settled",
                    [
                        index as f64,
                        selection.dataset as u8 as f64,
                        selection.validation as u8 as f64,
                        snapshot.revision as f64,
                    ],
                );
                if index == 7 {
                    let unchanged = model.file_dialog == self.benchmark_dialog
                        && train.datasetsourcedir == self.benchmark_source
                        && snapshot.revision == self.settings_revision;
                    if !unchanged {
                        return driver.fail_task("disabled benchmark source control changed state");
                    }
                    reporting::record!(
                        "integration.benchmark_inactive",
                        DATASET_BROWSE,
                        "unchanged",
                        [7.0, 1.0, snapshot.revision as f64, 0.0],
                    );
                }
                let visibility = reporting::benchmark_visibility(
                    index,
                    enabled,
                    selection.dataset,
                    snapshot.revision,
                );
                if index == 11 {
                    self.perceptual_baseline = perceptual_control_values(
                        &settings.draft.as_ref().unwrap().workflows.train,
                    );
                    driver.phase = Phase::PerceptualControl(0);
                    visibility.chain(self.arm_perceptual_control(driver, widgets, 0))
                } else {
                    visibility.chain(driver.advance_to(Phase::BenchmarkChoice(index + 1)))
                }
            }
            Phase::PerceptualControl(index) => self.arm_perceptual_control(driver, widgets, index),
            Phase::AwaitPerceptualControl(index) => {
                let mut expected = self.perceptual_baseline;
                for step in 0..=index {
                    expected[perceptual_control_slot(step)] ^= true;
                }
                let snapshot = some_or_wait!(settled_settings_snapshot(
                    model,
                    settings,
                    self.settings_revision
                ));
                let train = &snapshot.settingsstate.workflows.train;
                if perceptual_control_values(train) != expected
                    || (index >= 4
                        && train.compileresizemethod != crate::generated::RgbResizeMethod::Native)
                {
                    return Task::none();
                }
                self.settings_revision = snapshot.revision;
                if index == 5 {
                    reporting::record!(
                        "integration.perceptual_controls",
                        "train.perceptual",
                        "independent-round-trip",
                        [1.0, 1.0, 1.0, snapshot.revision as f64],
                    );
                    driver.phase = Phase::DatasetSource;
                    widgets.arm_scrolled(driver, DATASET_SOURCE, RelativeOffset::START)
                } else {
                    driver.phase = Phase::PerceptualControl(index + 1);
                    self.arm_perceptual_control(driver, widgets, index + 1)
                }
            }
            Phase::DatasetSource => widgets.arm(driver, DATASET_SOURCE),
            Phase::AwaitDatasetSource
                if settings.draft.as_ref().is_some_and(|draft| {
                    draft.workflows.train.datasetsourcedir == driver.dataset_source
                }) =>
            {
                driver.phase = Phase::CompiledDirectory;
                widgets.arm(driver, COMPILED_DIRECTORY)
            }
            Phase::CompiledDirectory => widgets.arm(driver, COMPILED_DIRECTORY),
            Phase::AwaitCompiledDirectory
                if settings.draft.as_ref().is_some_and(|draft| {
                    draft.workflows.train.compileddatasetdir == driver.compiled_directory
                }) =>
            {
                driver.advance_to(Phase::CompileDimensions)
            }
            Phase::CompileDimensions => {
                if super::reporting_enabled()
                    && !self
                        .presentation
                        .frame
                        .as_ref()
                        .is_some_and(|frame| frame.key == 40)
                {
                    return Task::none();
                }
                widgets.arm(driver, COMPILE_DIMENSIONS)
            }
            Phase::AwaitCompileDimensions
                if !settings.has_local_edits()
                    && (!super::reporting_enabled() || self.presentation.settled(41))
                    && settings
                        .draft
                        .as_ref()
                        .is_some_and(|draft| draft.workflows.train.compiledimensions) =>
            {
                driver.phase = Phase::CompileResizeMode;
                widgets.arm_scrolled(driver, self.compile_resize_control(), RelativeOffset::START)
            }
            Phase::CompileResizeMode => {
                widgets.arm_scrolled(driver, self.compile_resize_control(), RelativeOffset::START)
            }
            Phase::AwaitCompileResizeMode
                if !settings.has_local_edits()
                    && settings.draft.as_ref().is_some_and(|draft| {
                        use crate::generated::RgbResizeMethod;
                        let train = &draft.workflows.train;
                        train.compileresizemethod
                            == [
                                RgbResizeMethod::TorchBilinear,
                                RgbResizeMethod::TorchBilinearAntialias,
                                RgbResizeMethod::Native,
                                RgbResizeMethod::Native,
                            ][self.compile_method_step]
                            && (self.compile_method_step < 3
                                || train.compileresizemode
                                    == crate::generated::ImageResizeMode::Letterbox)
                    }) =>
            {
                let train = &settings.draft.as_ref().unwrap().workflows.train;
                if train.compileperceptualdownscale {
                    return driver
                        .fail_task("Resize method selection retained perceptual downscaling");
                }
                reporting::record!(
                    "integration.rgb_resampling",
                    self.compile_resize_control(),
                    "rendered-dataset-selection",
                    [
                        self.compile_method_step as f64,
                        train.compileresizemethod as u8 as f64,
                        train.compileperceptualdownscale as u8 as f64,
                        1.0,
                    ],
                );
                if self.compile_method_step < 3 {
                    self.compile_method_step += 1;
                    driver.phase = Phase::CompileResizeMode;
                    return widgets.arm_scrolled(
                        driver,
                        self.compile_resize_control(),
                        RelativeOffset::START,
                    );
                }
                driver.phase = Phase::CompileResolution;
                widgets.arm(driver, COMPILE_RESOLUTION)
            }
            Phase::CompileResolution => widgets.arm(driver, COMPILE_RESOLUTION),
            Phase::AwaitCompileResolution
                if settings.draft.as_ref().is_some_and(|draft| {
                    draft.workflows.train.request.resolution.to_string() == driver.resolution
                }) =>
            {
                let revision = model
                    .settings_snapshot
                    .as_ref()
                    .map_or(0, |snapshot| snapshot.revision);
                driver.phase = Phase::AwaitDatasetSettings(revision);
                Task::none()
            }
            Phase::AwaitDatasetSettings(_) => {
                let snapshot = some_or_wait!(model.settings_snapshot.as_ref());
                let train = &snapshot.settingsstate.workflows.train;
                if train.compilebenchmarkdatasetoverride
                    || train.datasetsourcedir != driver.dataset_source
                    || train.compileddatasetdir != driver.compiled_directory
                    || train.request.resolution.to_string() != driver.resolution
                    || !train.compiledimensions
                    || train.compileresizemode != crate::generated::ImageResizeMode::Letterbox
                    || !train.usecompileddirectorydefaults
                    || !snapshot.exploresource.available
                    || snapshot.exploresource.selection
                        != crate::generated::ExploreDatasetSource::Train
                    || settings.has_local_edits()
                    || !model.dataset_compile_available()
                {
                    return Task::none();
                }
                reporting::record!(
                    "integration.dataset_configured",
                    COMPILE_RESOLUTION,
                    "typed-settings",
                    [snapshot.revision as f64, 1.0, 0.0, 0.0],
                );
                if !self.fixtures_complete
                    && super::reporting_enabled()
                    && (driver.viewer_scenario.is_empty()
                        || (driver.session.profile == "dpi" && driver.control_sequence == 1))
                {
                    self.presentation.install(0);
                    driver.advance_to(Phase::DatasetFixture(0))
                } else if driver.reuse_compiled {
                    driver.phase = Phase::ExploreNavigation;
                    widgets.arm(
                        driver,
                        crate::view::navigation::stable_id(FeatureId::Explore),
                    )
                } else {
                    driver.phase = Phase::Compile;
                    widgets.arm_scrolled(driver, COMPILE_DATASET, RelativeOffset::END)
                }
            }
            Phase::DatasetFixture(index) => {
                let key = 200 + u16::from(index);
                if !self.presentation.settled(key) || self.presentation.pixels != Some(key) {
                    return Task::none();
                }
                if index == 0 && !self.presentation.custody_complete() {
                    return Task::none();
                }
                reporting::record!(
                    "integration.dataset_fixture",
                    "dataset.presentation",
                    "rendered-component",
                    [
                        index.into(),
                        key.into(),
                        f64::from(self.presentation.frames),
                        1.0,
                    ],
                );
                if index + 1 < super::dataset_presentation::FIXTURE_COUNT {
                    self.presentation.install(index + 1);
                    driver.advance_to(Phase::DatasetFixture(index + 1))
                } else {
                    self.fixtures_complete = true;
                    self.presentation.fixture = None;
                    driver.advance_to(Phase::DatasetDisclosure(0))
                }
            }
            Phase::DatasetDisclosure(index) => {
                let key = 50 + u16::from(index);
                if !self.presentation.settled(key) {
                    return Task::none();
                }
                let frame = self.presentation.frame.as_ref().unwrap();
                let Some(toggle) = frame.disclosure else {
                    return driver.fail_task("Diagnostics disclosure is clipped or absent");
                };
                if index < 2 {
                    if !click(crate::presentation_surface::physical_bounds(
                        toggle,
                        driver.input_scale,
                    )) {
                        driver.fail("Non-Dataset disclosure click failed");
                    }
                    driver.advance_to(Phase::DatasetDisclosure(index + 1))
                } else {
                    driver.advance_to(Phase::DatasetInput(0))
                }
            }
            Phase::DatasetInput(index) => self.dataset_input(driver, model, settings, index),
            Phase::AwaitCompileCancelled => {
                let dataset = some_or_wait!(model.workflow.dataset.as_ref());
                if dataset.active {
                    return Task::none();
                }
                if dataset.terminal.outcome != crate::generated::ArtifactTerminalOutcome::Cancelled
                {
                    return driver.fail_task("Compile completed before real Stop settled");
                }
                if !self.presentation.settled(101)
                    || !self.presentation.frame.as_ref().is_some_and(|frame| {
                        frame
                            .row(crate::view::train::dataset::progress::AREA_ID)
                            .is_some_and(|row| row.text.contains("Cancelled"))
                            && crate::view::train::dataset::progress::TRACK_IDS
                                .iter()
                                .all(|id| frame.row(id).is_none())
                    })
                {
                    return Task::none();
                }
                self.cancelled_generation = dataset.generation;
                reporting::record!(
                    "integration.compile_cancelled",
                    COMPILE_PROGRESS,
                    "native-inactive",
                    [dataset.generation as f64, 0.0, 0.0, 0.0],
                );
                driver.advance_to(Phase::Compile)
            }
            Phase::Compile => widgets.arm_scrolled(driver, COMPILE_DATASET, RelativeOffset::END),
            phase @ (Phase::AwaitCompileProgress | Phase::AwaitCompileCompletion) => {
                let dataset = some_or_wait!(model.workflow.dataset.as_ref());
                let compile_succeeded = dataset.terminal.outcome
                    == crate::generated::ArtifactTerminalOutcome::Succeeded;
                if matches!(phase, Phase::AwaitCompileProgress)
                    && compile_succeeded
                    && dataset.generation > self.cancelled_generation
                {
                    return driver
                        .fail_task("Native compile completed before active progress was observed");
                }
                if matches!(phase, Phase::AwaitCompileProgress)
                    && dataset.active
                    && dataset.generation > self.cancelled_generation
                    && (!dataset.progress.activity.is_empty() || dataset.progress.total != 0)
                {
                    reporting::record!(
                        "integration.compile_progress",
                        COMPILE_PROGRESS,
                        &dataset.progress.activity,
                        [
                            dataset.generation as f64,
                            dataset.progress.completed as f64,
                            dataset.progress.total as f64,
                            dataset.progress.droppedinstances as f64,
                        ],
                    );
                    reporting::record!(
                        "integration.compile_metrics",
                        COMPILE_PROGRESS,
                        "elapsed-eta-throughput-dropped",
                        [
                            dataset.progress.elapsedseconds as f64,
                            dataset.progress.remainingseconds as f64,
                            dataset.progress.throughputpersecond as f64,
                            dataset.progress.droppedinstances as f64,
                        ],
                    );
                    self.compile_resize_step = 0;
                    self.compile_resize_pending = false;
                    driver.phase = Phase::CompileProgress;
                    return driver.advance_to(Phase::CompileProgress);
                }
                if compile_succeeded
                    && self.cancelled_generation != 0
                    && dataset.generation > self.cancelled_generation
                    && matches!(phase, Phase::AwaitCompileCompletion)
                {
                    let split = dataset.inspection.splits.first();
                    reporting::record!(
                        "integration.dataset_complete",
                        DATASET_STATUS,
                        &dataset.terminal.artifact,
                        [
                            dataset.generation as f64,
                            split.map_or(0.0, |value| value.imagecount as f64),
                            split.map_or(0.0, |value| value.width as f64),
                            split.map_or(0.0, |value| value.height as f64),
                        ],
                    );
                    driver.phase = Phase::DatasetStatus;
                    return widgets.arm(driver, DATASET_STATUS);
                }
                Task::none()
            }
            Phase::CompileProgress => {
                if model
                    .workflow
                    .dataset
                    .as_ref()
                    .is_none_or(|dataset| !dataset.active)
                {
                    return driver.fail_task(
                        "Bounded native fixture completed before active rendered evidence",
                    );
                }
                // Container presence precedes its revealed captions. Observe
                // the settled draw before either Stop or the completion check.
                if !self.presentation.settled(100) {
                    return Task::none();
                }
                if !self.presentation.frame.as_ref().is_some_and(|frame| {
                    frame.key == 100
                        && frame.native.as_ref().is_some_and(|native| {
                            native.generation == model.workflow.dataset.as_ref().unwrap().generation
                        })
                        && frame
                            .row(crate::view::train::dataset::progress::WORK_ID)
                            .is_some_and(|row| !row.text.is_empty())
                        && crate::view::train::dataset::progress::TRACK_IDS
                            .iter()
                            .all(|id| frame.row(id).is_some())
                }) {
                    return Task::none();
                }
                #[cfg(target_arch = "wasm32")]
                if self.compile_resize_step < 4 {
                    let dataset = model.workflow.dataset.as_ref().unwrap();
                    if !self.compile_resize_pending {
                        if !super::dataset_presentation::compile_resize(
                            self.compile_resize_step,
                            dataset.generation as f64,
                            dataset.revision as f64,
                            true,
                        ) {
                            driver.fail("Active compile resize request failed");
                        } else {
                            self.compile_resize_pending = true;
                            self.presentation.stable = 0;
                        }
                        return Task::none();
                    }
                    if !super::dataset_presentation::compile_resize(
                        self.compile_resize_step,
                        dataset.generation as f64,
                        dataset.revision as f64,
                        false,
                    ) {
                        return Task::none();
                    }
                    self.compile_resize_step += 1;
                    self.compile_resize_pending = false;
                    return Task::none();
                }
                widgets.arm(driver, COMPILE_PROGRESS)
            }
            Phase::CompileActionWithProgress => widgets.arm(driver, COMPILE_DATASET),
            Phase::DatasetStatus => widgets.arm(driver, DATASET_STATUS),
            _ => Task::none(),
        }
    }
    /// Drive one dataset interaction using settled frame geometry and verify its effects.
    fn dataset_input(
        &mut self,
        driver: &mut Driver,
        model: &ApplicationModel,
        settings: &crate::view::settings::SettingsModel,
        index: u8,
    ) -> Task<RootMessage> {
        if self.presentation.input_pending
            || !self
                .presentation
                .settled(super::dataset_presentation::input_key(index))
        {
            return Task::none();
        }
        let snapshot = some_or_wait!(
            model
                .settings_snapshot
                .as_ref()
                .filter(|_| !settings.has_local_edits())
        );
        let train = &snapshot.settingsstate.workflows.train;
        let frame = self.presentation.frame.as_ref().unwrap().clone();
        let field = frame.row("train.dataset.split.input");
        let infer = frame.row(crate::view::train::dataset::INFER_SPLITS_ID);
        let field_id = crate::generated::constraint_workflowstrainrequesttraincompiledpath()
            .stable_field_id
            .to_string();
        let scale = driver.input_scale;
        let dispatch =
            |state: &mut super::dataset_presentation::State, action, next, bounds, value: &str| {
                state.input_pending = true;
                super::dataset_presentation::input(action, next, bounds, scale, value);
                Task::none()
            };
        let click_row = |driver: &mut Driver,
                         row: Option<&super::dataset_presentation::Row>,
                         next,
                         failure: &str| {
            let row = some_or_wait!(row);
            if !widget_ops::contains_rectangle(frame.page, row.bounds) {
                // The next observed draw supplies the translated target before input.
                return widget_ops::scroll_control_into_view(
                    row.id.into(),
                    AnnotationReveal::Control,
                );
            }
            if !click(row.bounds * scale) {
                driver.fail(failure);
            }
            driver.advance_to(Phase::DatasetInput(next))
        };
        match index {
            0 => {
                if self.presentation.input_original.is_empty() {
                    self.presentation.input_original = train.request.traincompiledpath.clone();
                    self.presentation.input_viewport = frame.viewport;
                    self.presentation.input_selection = Some(train.benchmarkselection.clone());
                    #[cfg(target_arch = "wasm32")]
                    super::canvas_size_js(480.0, 900.0);
                    return driver.advance_to(Phase::DatasetInput(0));
                }
                #[cfg(target_arch = "wasm32")]
                if !super::canvas_size_settled_js(480.0, 900.0) {
                    return Task::none();
                }
                // The browser backing size can settle before Iced reports the
                // resized draw. Never click coordinates from the prior viewport.
                if (frame.viewport.width * scale - 480.0).abs() >= 1.0 {
                    return Task::none();
                }
                click_row(driver, infer, 1, "Dataset split disclosure click failed")
            }
            1 if !train.usecompileddirectorydefaults => {
                widget_ops::scroll_control_into_view(field_id, AnnotationReveal::Control)
                    .chain(driver.advance_to(Phase::DatasetInput(2)))
            }
            2 => field.map_or_else(Task::none, |row| {
                dispatch(&mut self.presentation, 4, 3, row.bounds, "48")
            }),
            3 if frame.offset.y > 0.0 => {
                // Establish the second scroll offset without starting another
                // wheel gesture inside the vertical scroller's transaction.
                iced::widget::operation::scroll_by(
                    crate::view::HORIZONTAL_SCROLL_ID,
                    iced::widget::operation::AbsoluteOffset { x: 8.0, y: 0.0 },
                )
                .chain(driver.advance_to(Phase::DatasetInput(12)))
            }
            12 if frame.offset.y > 0.0 && frame.horizontal > 0.0 => field
                .map_or_else(Task::none, |row| {
                    dispatch(&mut self.presentation, 0, 4, row.bounds, "")
                }),
            4 => {
                let selected =
                    some_or_wait!(frame.selected.as_ref().filter(|value| !value.is_empty()));
                let row = some_or_wait!(field);
                self.presentation.input_expected = row.text.replacen(selected, "x", 1);
                dispatch(&mut self.presentation, 1, 5, row.bounds, "")
            }
            5 if train.request.traincompiledpath == self.presentation.input_expected => {
                reporting::record!(
                    "integration.dataset_drag_edit",
                    "train.dataset.split.input",
                    "native-settled",
                    [
                        frame.offset.y.into(),
                        frame.horizontal.into(),
                        snapshot.revision as f64,
                        1.0,
                    ],
                );
                let original = self.presentation.input_original.clone();
                field.map_or_else(Task::none, |row| {
                    dispatch(&mut self.presentation, 5, 6, row.bounds, &original)
                })
            }
            6 if train.request.traincompiledpath == self.presentation.input_original => {
                widget_ops::scroll_control_into_view(
                    BENCHMARK_OVERRIDE.into(),
                    AnnotationReveal::Control,
                )
                .chain(driver.advance_to(Phase::DatasetInput(18)))
            }
            18 => click_row(
                driver,
                frame.row(BENCHMARK_OVERRIDE),
                13,
                "Coconut retained-input override click failed",
            ),
            13 if train.compilebenchmarkdatasetoverride => click_row(
                driver,
                frame.row(crate::view::train::BENCHMARK_COCONUT_ID),
                14,
                "Coconut retained-input recipe click failed",
            ),
            14 if train.benchmarkselection.dataset
                == crate::generated::BenchmarkDatasetVariant::Coconut =>
            {
                let row = some_or_wait!(frame.row(crate::view::train::RECOVER_DROPPED_MASKS_ID));
                self.presentation.pressed = row.bounds;
                dispatch(&mut self.presentation, 2, 7, row.bounds, "")
            }
            7 => dispatch(&mut self.presentation, 4, 8, frame.page, "10000"),
            8 => {
                let row = some_or_wait!(frame.row(crate::view::train::RECOVER_DROPPED_MASKS_ID));
                if row.bounds.intersection(&frame.page).is_some() {
                    return Task::none();
                }
                let pressed = self.presentation.pressed;
                dispatch(&mut self.presentation, 3, 9, pressed, "")
            }
            9 if train.benchmarkselection.recoverdroppedmasks
                == self
                    .presentation
                    .input_selection
                    .as_ref()
                    .unwrap()
                    .recoverdroppedmasks =>
            {
                widget_ops::scroll_control_into_view(
                    BENCHMARK_OVERRIDE.into(),
                    AnnotationReveal::Control,
                )
                .chain(driver.advance_to(Phase::DatasetInput(10)))
            }
            10 if train.benchmarkselection.recoverdroppedmasks
                == self
                    .presentation
                    .input_selection
                    .as_ref()
                    .unwrap()
                    .recoverdroppedmasks =>
            {
                reporting::record!(
                    "integration.dataset_offscreen_release",
                    crate::view::train::RECOVER_DROPPED_MASKS_ID,
                    "native-unchanged",
                    [snapshot.revision as f64, 1.0, 0.0, 0.0],
                );
                driver.advance_to(Phase::DatasetInput(19))
            }
            19..=23 => {
                if index > 19
                    && self.presentation.pixels
                        != Some(super::dataset_presentation::input_key(index))
                {
                    return Task::none();
                }
                let id = [
                    crate::view::train::BENCHMARK_CUSTOM_ID,
                    crate::view::train::RECOVER_DROPPED_MASKS_ID,
                    crate::view::train::COCONUT_VALIDATION_ID,
                    crate::view::train::STOCK_VALIDATION_ID,
                    "train.dataset.validation.coconut_stock.description",
                ][usize::from(index - 19)];
                widget_ops::scroll_control_into_view(id.into(), AnnotationReveal::Control)
                    .chain(driver.advance_to(Phase::DatasetInput(index + 1)))
            }
            24 => {
                if self.presentation.pixels != Some(super::dataset_presentation::input_key(index)) {
                    return Task::none();
                }
                widget_ops::scroll_control_into_view(
                    crate::view::train::BENCHMARK_CUSTOM_ID.into(),
                    AnnotationReveal::Control,
                )
                .chain(driver.advance_to(Phase::DatasetInput(25)))
            }
            25 => {
                if self.presentation.input_selection.as_ref().unwrap().dataset
                    == crate::generated::BenchmarkDatasetVariant::CocoCustom
                {
                    click_row(
                        driver,
                        frame.row(crate::view::train::BENCHMARK_CUSTOM_ID),
                        15,
                        "Coconut retained-input recipe restoration failed",
                    )
                } else {
                    driver.advance_to(Phase::DatasetInput(15))
                }
            }
            15 if train.benchmarkselection
                == *self.presentation.input_selection.as_ref().unwrap() =>
            {
                click_row(
                    driver,
                    frame.row(BENCHMARK_OVERRIDE),
                    16,
                    "Coconut retained-input override restoration failed",
                )
            }
            16 if !train.compilebenchmarkdatasetoverride => {
                widget_ops::scroll_control_into_view(field_id, AnnotationReveal::Control)
                    .chain(iced::widget::operation::scroll_by(
                        crate::view::PAGE_SCROLL_ID,
                        iced::widget::operation::AbsoluteOffset { x: 0.0, y: -80.0 },
                    ))
                    .chain(driver.advance_to(Phase::DatasetInput(17)))
            }
            17 => click_row(
                driver,
                infer,
                11,
                "Dataset infer-splits restoration click failed",
            ),
            11 if train.usecompileddirectorydefaults
                && train.request.traincompiledpath == self.presentation.input_original =>
            {
                #[cfg(target_arch = "wasm32")]
                super::restore_canvas_size_js();
                driver.advance_to(Phase::DatasetInput(26))
            }
            26 if frame.viewport == self.presentation.input_viewport => {
                // Navigation must use the restored Iced layout, after the
                // browser's canvas resize has reached an actual settled draw.
                driver.advance_to(Phase::AwaitDatasetSettings(snapshot.revision))
            }
            _ => Task::none(),
        }
    }
    /// Resolve the stable control required by a pending lifecycle lookup.
    pub(super) fn expected_lifecycle(&self, driver: &Driver) -> Option<String> {
        Some(match driver.phase {

            Phase::SettingsOpen => "navigation.settings".to_owned(),
            Phase::SettingsModal => SETTINGS_MODAL.to_owned(),
            Phase::SettingsGroup(index) => SETTINGS_GROUPS[index].to_owned(),
            Phase::SettingsScaleDrag => SETTINGS_SCALE_TRACK.to_owned(),
            Phase::SettingsShowFps => SETTINGS_SHOW_FPS.to_owned(),
            Phase::SettingsRestoreShowFps => SETTINGS_SHOW_FPS.to_owned(),
            Phase::SettingsNumeric { index, part } => settings_numeric_id(index, part),
            Phase::SettingsFooter => SETTINGS_FOOTER.to_owned(),
            Phase::SettingsReset => SETTINGS_RESET.to_owned(),
            Phase::SettingsClose => SETTINGS_CLOSE.to_owned(),
            Phase::TrainNavigation => {
                crate::view::navigation::stable_id(FeatureId::Train).to_owned()
            }
            Phase::PageNavigation(page) => crate::view::navigation::stable_id(page).to_owned(),
            Phase::PageRegion { page, index } => region_id(page, index).to_owned(),
            Phase::PagePrimary(page) => crate::view::workflow::Composition::new(page, 0.0)
                .stable_id(crate::view::workflow::Region::PrimaryAction)
                .to_owned(),
            Phase::TrainModelCard => TRAIN_MODEL_CARD.to_owned(),
            Phase::TrainModelPart(index) => TRAIN_MODEL_PARTS[index].to_owned(),
            Phase::TrainModelProgress => TRAIN_MODEL_PROGRESS.to_owned(),
            Phase::ReturnTrain => crate::view::navigation::stable_id(FeatureId::Train).to_owned(),
            Phase::AdvancedField(index) => advanced_field_id(index),
            Phase::AdvancedSpinnerEdge { index, .. } => advanced_field_id(index),
            Phase::AdvancedSpinnerWheel(index) => advanced_field_id(index),
            Phase::AdvancedNumericEdit(index) => advanced_field_id(index),
            Phase::AdvancedAssignment => train::MATCH_FREE_ASSIGNMENT_ID.to_owned(),
            Phase::AdvancedMatchFree(index) => match_free_field_id(index),
            Phase::AdvancedDenoisingToggle => crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisingenabled()
                .stable_field_id
                .to_string(),
            Phase::AdvancedDenoising(index) => denoising_field_id(index),
            Phase::AdvancedLayout(index) => advanced_layout_field(index).0,
            Phase::StatusTrigger => crate::view::status::TRIGGER_ID.to_owned(),
            Phase::StatusPanel => STATUS_PANEL.to_owned(),
            Phase::StatusCopy => format!("status.{}.copy", self.status_notice),
            Phase::StatusDismiss => format!("status.{}.dismiss", self.status_notice),
            Phase::TrainCard => TRAIN_CARD.to_owned(),
            Phase::CompileOptions => train::dataset::OPTIONS_ID.into(),
            Phase::CompileOptionsVisible { .. } => COMPILE_DIMENSIONS.to_owned(),
            Phase::DatasetBrowse => DATASET_BROWSE.to_owned(),
            Phase::BenchmarkOverride => BENCHMARK_OVERRIDE.to_owned(),
            Phase::BenchmarkRestore => BENCHMARK_OVERRIDE.to_owned(),
            Phase::BenchmarkChoice(index) => self.benchmark_choice(index).0.to_owned(),
            Phase::DatasetSource => DATASET_SOURCE.to_owned(),
            Phase::CompiledDirectory => COMPILED_DIRECTORY.to_owned(),
            Phase::PerceptualControl(index) => perceptual_control_id(index, self.perceptual_baseline[2]),
            Phase::CompileDimensions => COMPILE_DIMENSIONS.to_owned(),
            Phase::CompileResizeMode => self.compile_resize_control().to_owned(),
            Phase::CompileResolution => COMPILE_RESOLUTION.to_owned(),
            Phase::Compile | Phase::CompileActionWithProgress => COMPILE_DATASET.to_owned(),
            Phase::CompileProgress => COMPILE_PROGRESS.to_owned(),
            Phase::DatasetStatus => DATASET_STATUS.to_owned(),
            _ => return None,
        })
    }
    /// Handle a measured lifecycle widget and return any Train action to route.
    pub(super) fn located_lifecycle(
        &mut self,
        driver: &mut Driver,
        widgets: &mut widget_ops::RevealState,
        bounds: Rectangle,
        input_bounds: Rectangle,
    ) -> Option<train::Message> {
        match driver.phase.clone() {
            Phase::SettingsOpen => {
                driver.phase = Phase::AwaitSettings;
                if !click(input_bounds) {
                    driver.fail("Firefox Settings click dispatch failed");
                }
                None
            }
            Phase::SettingsModal => {
                driver.phase = Phase::SettingsGroup(0);
                None
            }
            Phase::SettingsGroup(index) => {
                driver.phase = if index + 1 < SETTINGS_GROUPS.len() {
                    Phase::SettingsGroup(index + 1)
                } else {
                    Phase::SettingsScaleDrag
                };
                None
            }
            Phase::SettingsScaleDrag => {
                #[cfg(target_arch = "wasm32")]
                let dispatched = slider_drag_js(
                    f64::from(input_bounds.x),
                    f64::from(input_bounds.y),
                    f64::from(input_bounds.width),
                    f64::from(input_bounds.height),
                ) == 1;
                #[cfg(not(target_arch = "wasm32"))]
                let dispatched = false;
                if !dispatched {
                    driver.fail("Firefox UI-scale pointer drag dispatch failed");
                    return None;
                }
                driver.phase = Phase::AwaitSettingsScaleDrag;
                None
            }
            Phase::SettingsShowFps => {
                driver.phase = Phase::AwaitSettingsShowFps;
                if !click(input_bounds) {
                    driver.fail("Firefox Show FPS click dispatch failed");
                }
                None
            }
            Phase::SettingsRestoreShowFps => {
                driver.phase = Phase::AwaitSettingsShowFpsRestored;
                if !click(input_bounds) {
                    driver.fail("Firefox Show FPS restore click dispatch failed");
                }
                None
            }
            Phase::SettingsNumeric { index, part } => {
                driver.phase = if part < 2 {
                    Phase::SettingsNumeric {
                        index,
                        part: part + 1,
                    }
                } else if index + 1 < SETTINGS_NUMERIC_CONTROLS.len() {
                    Phase::SettingsNumeric {
                        index: index + 1,
                        part: 0,
                    }
                } else {
                    Phase::SettingsFooter
                };
                None
            }
            Phase::SettingsFooter => {
                driver.phase = Phase::SettingsReset;
                None
            }
            Phase::SettingsReset => {
                driver.phase = Phase::SettingsClose;
                None
            }
            Phase::SettingsClose => {
                driver.phase = Phase::AwaitSettingsClosed;
                if !click(input_bounds) {
                    driver.fail("Firefox Settings close dispatch failed");
                }
                None
            }
            Phase::PageNavigation(page) => {
                driver.phase = Phase::AwaitPage(page);
                if !click(input_bounds) {
                    driver.fail("Firefox navigation click dispatch failed");
                }
                None
            }
            Phase::PageRegion { page, index } => {
                reporting::record!(
                    "integration.page_region",
                    region_id(page, index),
                    crate::view::navigation::label(page),
                    [
                        f64::from(bounds.x),
                        f64::from(bounds.y),
                        f64::from(bounds.width),
                        f64::from(bounds.height),
                    ],
                );
                let composition = crate::view::workflow::Composition::new(page, 0.0);
                if index + 1 < composition.audit_regions().len() {
                    driver.phase = Phase::PageRegion {
                        page,
                        index: index + 1,
                    };
                } else {
                    driver.phase = Phase::PagePrimary(page);
                }
                None
            }
            Phase::PagePrimary(page) => {
                driver.phase = Phase::AwaitPagePrimary(page);
                None
            }
            Phase::TrainModelCard => {
                driver.phase = Phase::TrainModelPart(0);
                None
            }
            Phase::TrainModelPart(index) => {
                driver.phase = if index + 1 < TRAIN_MODEL_PARTS.len() {
                    Phase::TrainModelPart(index + 1)
                } else {
                    Phase::TrainModelProgress
                };
                None
            }
            Phase::TrainModelProgress => {
                driver.phase = crate::view::workflow::Composition::new(FeatureId::Train, 0.0)
                    .next_ordinary_page()
                    .map_or(Phase::ReturnTrain, Phase::PageNavigation);
                None
            }
            Phase::ReturnTrain => {
                driver.phase = Phase::AwaitReturnTrain;
                if !click(input_bounds) {
                    driver.fail("Firefox Train navigation click dispatch failed");
                }
                None
            }
            Phase::AdvancedField(index) => {
                driver.phase = if index == 2 || index == 4 {
                    Phase::AdvancedSpinnerEdge { index, upper: true }
                } else if index + 1 < 8 {
                    Phase::AdvancedField(index + 1)
                } else {
                    Phase::AdvancedAssignment
                };
                None
            }
            Phase::AdvancedSpinnerEdge { index, upper } => {
                if !click(input_bounds) {
                    driver.fail("Firefox numeric-field edge click dispatch failed");
                    return None;
                }
                driver.phase = Phase::AdvancedSpinnerVerify { index, upper };
                None
            }
            Phase::AdvancedSpinnerWheel(index) => {
                if !wheel_number_input(input_bounds) {
                    driver.fail("Firefox numeric-field wheel dispatch failed");
                    return None;
                }
                // The containing page may scroll even when the number ignores
                // the wheel. Locate the next input after Iced applies that event.
                driver.phase = Phase::AwaitAdvancedSpinnerWheel(index);
                None
            }
            Phase::AdvancedNumericEdit(index) => {
                if !widgets.replace_numeric_input(input_bounds, self.numeric_selection_length) {
                    driver.fail("Firefox numeric-field text replacement dispatch failed");
                    return None;
                }
                driver.phase = Phase::AwaitAdvancedNumericDraft(index);
                None
            }
            Phase::AdvancedAssignment => {
                driver.phase = Phase::AwaitAdvancedAssignmentDraft;
                if !click(input_bounds) {
                    driver.fail("Firefox Match-Free assignment click dispatch failed");
                }
                None
            }
            Phase::AdvancedMatchFree(index) => {
                driver.phase = if index + 1 < 3 {
                    Phase::AdvancedMatchFree(index + 1)
                } else {
                    Phase::AdvancedDenoisingToggle
                };
                None
            }
            Phase::AdvancedDenoisingToggle => {
                driver.phase = Phase::AwaitAdvancedDenoisingDraft;
                if !click(input_bounds) {
                    driver.fail("Firefox denoising toggle click dispatch failed");
                }
                None
            }
            Phase::AdvancedDenoising(index) => {
                driver.phase = if index + 1 < 4 {
                    Phase::AdvancedDenoising(index + 1)
                } else {
                    Phase::AdvancedLayout(0)
                };
                None
            }
            Phase::AdvancedLayout(index) => {
                driver.phase = if index + 1 < AUGMENTATION_START + AUGMENTATION_FIELDS.len() {
                    Phase::AdvancedLayout(index + 1)
                } else {
                    Phase::CompileOptionsVisible { clicked: false }
                };
                None
            }
            Phase::StatusTrigger => {
                driver.phase = Phase::StatusPanel;
                if !click(input_bounds) {
                    driver.fail("Status trigger click failed");
                }
                None
            }
            Phase::StatusPanel => {
                driver.phase = if self.status_fixture {
                    Phase::StatusExercise(0)
                } else {
                    Phase::StatusCopy
                };
                None
            }
            Phase::StatusCopy => {
                driver.phase = Phase::AwaitStatusCopy;
                if !click(input_bounds) {
                    driver.fail("Firefox Status Copy click dispatch failed");
                }
                None
            }
            Phase::StatusDismiss => {
                driver.phase = Phase::AwaitStatusDismissed;
                if !click(input_bounds) {
                    driver.fail("Firefox Status Dismiss click dispatch failed");
                }
                None
            }
            Phase::TrainCard => {
                driver.phase = Phase::DatasetBrowse;
                None
            }
            Phase::CompileOptions => {
                driver.phase = Phase::CompileOptionsVisible { clicked: true };
                if !click(input_bounds) {
                    driver.fail("Could not open dataset compilation settings");
                }
                None
            }
            Phase::CompileOptionsVisible { .. } => {
                driver.phase = if driver.viewer_scenario.is_empty() {
                    Phase::TriggerError
                } else {
                    Phase::DatasetSource
                };
                None
            }
            Phase::DatasetBrowse => {
                driver.phase = Phase::BenchmarkOverride;
                None
            }
            Phase::BenchmarkOverride => {
                driver.phase = Phase::AwaitBenchmarkOverride;
                if !click(input_bounds) {
                    driver.fail("Firefox benchmark override click dispatch failed");
                }
                None
            }
            Phase::BenchmarkChoice(index) => {
                driver.phase = Phase::AwaitBenchmarkChoice(index);
                let keyboard = matches!(index, 2 | 3);
                if keyboard {
                    driver.activate_with_keyboard(self.benchmark_choice(index).0, index == 2);
                } else if !click(input_bounds) {
                    driver.fail("Firefox benchmark radio click dispatch failed");
                }
                reporting::record!(
                    "integration.benchmark_click",
                    self.benchmark_choice(index).0,
                    if keyboard { "keyboard" } else { "real-click" },
                    [index as f64, 1.0, 0.0, 0.0],
                );
                None
            }
            Phase::BenchmarkRestore => {
                driver.phase = Phase::AwaitBenchmarkRestored;
                if !click(input_bounds) {
                    driver.fail("Firefox benchmark override restore click dispatch failed");
                }
                None
            }
            Phase::DatasetSource => {
                driver.phase = Phase::AwaitDatasetSource;
                Some(train::Message::Dataset(train::dataset::Action::DataSource(
                    driver.dataset_source.clone(),
                )))
            }
            Phase::CompiledDirectory => {
                driver.phase = Phase::AwaitCompiledDirectory;
                Some(train::Message::Dataset(
                    train::dataset::Action::DataCompiledDirectory(
                        driver.compiled_directory.clone(),
                    ),
                ))
            }
            Phase::PerceptualControl(index) => {
                driver.phase = Phase::AwaitPerceptualControl(index);
                if !click(input_bounds) {
                    driver.fail("Firefox perceptual control click dispatch failed");
                }
                None
            }
            Phase::CompileDimensions => {
                driver.phase = Phase::AwaitCompileDimensions;
                Some(train::Message::Dataset(
                    train::dataset::Action::DataCompileDimensions(true),
                ))
            }
            Phase::CompileResizeMode => {
                driver.phase = Phase::AwaitCompileResizeMode;
                if self.compile_resize_control() == COMPILE_LETTERBOX {
                    driver.activate_with_keyboard(COMPILE_LETTERBOX, false);
                } else if !click(input_bounds) {
                    driver.fail("Firefox dataset resize radio click dispatch failed");
                }
                None
            }
            Phase::CompileResolution => {
                driver.phase = Phase::AwaitCompileResolution;
                Some(train::Message::Dataset(
                    train::dataset::Action::DataResolutionChanged(
                        driver.resolution.parse().unwrap_or_default(),
                    ),
                ))
            }
            Phase::DatasetStatus => {
                driver.phase = Phase::ExploreNavigation;
                None
            }
            Phase::CompileProgress => {
                driver.phase = Phase::CompileActionWithProgress;
                None
            }
            Phase::CompileActionWithProgress => {
                if self.cancelled_generation == 0 {
                    driver.phase = Phase::AwaitCompileCancelled;
                    if !click(input_bounds) {
                        driver.fail("Firefox real Stop dispatch failed");
                    }
                } else {
                    driver.phase = Phase::AwaitCompileCompletion;
                }
                None
            }
            _ => {
                driver.phase = match driver.phase {
                    Phase::TrainNavigation => Phase::AwaitTrain,
                    Phase::Compile => Phase::AwaitCompileProgress,
                    _ => driver.phase.clone(),
                };
                driver.click_located(input_bounds)
            }
        }
    }
}

impl State {
    /// Reveal the appropriate perceptual option unless another lookup is pending.
    pub(super) fn arm_perceptual_control(
        &mut self,
        driver: &mut Driver,
        widgets: &mut widget_ops::RevealState,
        index: usize,
    ) -> Task<RootMessage> {
        if !widgets.begin_location() {
            return Task::none();
        }
        reveal_control(
            perceptual_control_id(index, self.perceptual_baseline[2]),
            driver.generation,
            AnnotationReveal::Control,
        )
    }
}

impl State {
    /// Move an outstanding spinner wheel gesture into value verification.
    pub(super) fn wheel_delivered(&mut self, driver: &mut Driver) {
        if let Phase::AwaitAdvancedSpinnerWheel(index) = driver.phase {
            driver.phase = Phase::AdvancedSpinnerWheelVerify(index);
            reporting::record!(
                "integration.number_wheel_delivered",
                &advanced_field_id(index),
                "iced-widget-update-complete",
                [0.0; 4],
            );
        }
    }
}

/// Map six scripted edits to three independently tracked flags.
pub(super) fn perceptual_control_slot(index: usize) -> usize {
    [0, 1, 1, 0, 2, 2][index]
}

/// Resolve the augmentation or resampling control for the current edit and baseline.
pub(super) fn perceptual_control_id(index: usize, compile_baseline: bool) -> String {
    match perceptual_control_slot(index) {
        0 => {
            crate::generated::constraint_workflowstrainrequestgpuaugmentationenabled()
                .stable_field_id
        }
        1 => {
            crate::generated::constraint_workflowstrainrequestgpuaugmentationperceptualdownscale()
                .stable_field_id
        }
        _ => {
            let perceptual = if index == 4 {
                !compile_baseline
            } else {
                compile_baseline
            };
            return if perceptual {
                "train.dataset.resampling.perceptual"
            } else {
                "train.dataset.resampling.native"
            }
            .into();
        }
    }
    .to_string()
}

/// Read the three perceptual exercise flags from the training view.
pub(super) fn perceptual_control_values(train: &crate::generated::TrainViewState) -> [bool; 3] {
    [
        train.request.gpuaugmentation.enabled,
        train.request.gpuaugmentation.perceptualdownscale,
        train.compileperceptualdownscale,
    ]
}

/// First position assigned to augmentation in the advanced layout traversal.
const AUGMENTATION_START: usize = 30;
/// Ordered generated constraints identifying the nineteen augmentation inputs.
const AUGMENTATION_FIELDS: [crate::generated::SettingsLeafConstraint; 19] = [
    crate::generated::constraint_workflowstrainrequestgpuaugmentationgeometryprobability(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationgeometryminstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationgeometrymaxstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationresizeprobability(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationresizeminstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationresizemaxstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationcolorprobability(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationcolorminstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationcolormaxstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationnoiseprobability(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationnoiseminstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationnoisemaxstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationblurprobability(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationblurminstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationblurmaxstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationocclusionprobability(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationocclusionminstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationocclusionmaxstrength(),
    crate::generated::constraint_workflowstrainrequestgpuaugmentationcopypasteprobability(),
];

/// Return a measured advanced control identity and its diagnostic role.
pub(super) fn advanced_layout_field(index: usize) -> (String, String) {
    match index {
        0 => ("train.card.advanced".into(), "container".into()),
        1..=8 => (advanced_field_id(index - 1), format!("fixed-{}", index - 1)),
        9 => (train::MATCH_FREE_ASSIGNMENT_ID.into(), "assignment".into()),
        10 => (
            crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisingenabled()
                .stable_field_id
                .to_string(),
            "dn-toggle".into(),
        ),
        11..=13 => (
            match_free_field_id(index - 11),
            format!("match-free-{}", index - 11),
        ),
        14..=17 => (denoising_field_id(index - 14), format!("dn-{}", index - 14)),
        18..=19 => (
            format!("Train.{}.effective_batch", index == 19),
            format!("effective-{}", index - 18),
        ),
        20 => ("train.rank_batch".into(), "rank-batch".into()),
        21 => ("train.aggregate_batch".into(), "aggregate-batch".into()),
        22 => (
            crate::generated::constraint_workflowstrainrequestlanes()
                .stable_field_id
                .to_string(),
            "train-lanes".into(),
        ),
        23 => (
            crate::generated::constraint_workflowstrainrequestvalidationlanes()
                .stable_field_id
                .to_string(),
            "validation-lanes".into(),
        ),
        24 => (train::TRAINING_FIELDS_ID.into(), "training-grid".into()),
        25 => ("train.batch.automatic".into(), "batch-automatic".into()),
        26 => ("train.batch.counts".into(), "worker-counts".into()),
        27 => ("train.batch.caps".into(), "worker-caps".into()),
        28 => ("train.batch.apply".into(), "worker-apply".into()),
        29 => ("train.card.settings".into(), "training-basics".into()),
        _ => (
            AUGMENTATION_FIELDS[index - AUGMENTATION_START]
                .stable_field_id
                .to_string(),
            format!("augmentation-{}", index - AUGMENTATION_START),
        ),
    }
}

/// Resolve an in-range audit position through the requested page's composition.
pub(super) fn region_id(page: FeatureId, index: usize) -> &'static str {
    let composition = crate::view::workflow::Composition::new(page, 0.0);
    composition.stable_id(composition.audit_regions()[index])
}

/// Address a numeric control, label or value using part zero, one or two.
pub(super) fn settings_numeric_id(index: usize, part: usize) -> String {
    let control = SETTINGS_NUMERIC_CONTROLS[index];
    match part {
        0 => control.to_owned(),
        1 => format!("{control}.label"),
        2 => format!("{control}.value"),
        _ => unreachable!("Settings numeric audit has three rendered identities"),
    }
}

/// Resolve one of eight fixed advanced numeric fields by zero-based position.
pub(super) fn advanced_field_id(index: usize) -> String {
    let constraint = match index {
        0 => crate::generated::constraint_workflowstrainrequestbatchsize(),
        1 => crate::generated::constraint_workflowstrainrequestvalbatchsize(),
        2 => crate::generated::constraint_workflowstrainrequestepochs(),
        3 => crate::generated::constraint_workflowstrainrequestgradaccumsteps(),
        4 => crate::generated::constraint_workflowstrainrequestrecipelr(),
        5 => crate::generated::constraint_workflowstrainrequestrecipelrencoder(),
        6 => crate::generated::constraint_workflowstrainrequestrecipeweightdecay(),
        7 => crate::generated::constraint_workflowstrainrequestrecipemomentum(),
        _ => unreachable!("Advanced has eight fixed numeric controls"),
    };
    constraint.stable_field_id.to_string()
}

/// Resolve one of three match-free supervision settings.
pub(super) fn match_free_field_id(index: usize) -> String {
    let constraint = match index {
        0 => crate::generated::constraint_workflowstrainrequesttrainingsupervisionmatchfreerho(),
        1 => crate::generated::constraint_workflowstrainrequesttrainingsupervisionmatchfreecorrespondenceweight(),
        2 => crate::generated::constraint_workflowstrainrequesttrainingsupervisionmatchfreequeryweight(),
        _ => unreachable!("Match-Free has three numeric controls"),
    };
    constraint.stable_field_id.to_string()
}

/// Return the field identity for a denoising parameter at positions zero through three.
pub(super) fn denoising_field_id(index: usize) -> String {
    let constraint = match index {
        0 => crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisinggroups(),
        1 => crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisinglabelnoiseratio(),
        2 => crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisingcenternoisescale(),
        3 => crate::generated::constraint_workflowstrainrequesttrainingsupervisiondenoisingsizenoisescale(),
        _ => unreachable!("DN has four numeric controls"),
    };
    constraint.stable_field_id.to_string()
}

/// Read draft epochs for index two or effective learning rate otherwise, using the fallback without
/// a draft.
pub(super) fn advanced_control_value(
    settings: &crate::view::settings::SettingsModel,
    index: usize,
    fallback: f64,
) -> f64 {
    settings.draft.as_ref().map_or(fallback, |draft| {
        if index == 2 {
            f64::from(draft.workflows.train.request.epochs)
        } else {
            crate::generated::effective_trainrecipesettings_lr(
                &draft.workflows.train.request.recipe,
            )
        }
    })
}

/// Look up persisted epochs or effective learning rate when a snapshot exists.
pub(super) fn advanced_snapshot_value(model: &ApplicationModel, index: usize) -> Option<f64> {
    model.settings_snapshot.as_ref().map(|snapshot| {
        if index == 2 {
            f64::from(snapshot.settingsstate.workflows.train.request.epochs)
        } else {
            crate::generated::effective_trainrecipesettings_lr(
                &snapshot.settingsstate.workflows.train.request.recipe,
            )
        }
    })
}

/// Choose a distinct bounded value, replacement string and original character count when possible.
pub(super) fn numeric_edit_target(
    settings: &crate::view::settings::SettingsModel,
    index: usize,
) -> Option<(f64, String, usize)> {
    let draft = settings.draft.as_ref()?;
    let (current_text, target, target_text) = if index == 2 {
        let current = draft.workflows.train.request.epochs;
        let constraint = crate::generated::constraint_workflowstrainrequestepochs();
        let minimum = constraint.minimum.map_or(i32::MIN, |value| value as i32);
        let maximum = constraint.maximum.map_or(i32::MAX, |value| value as i32);
        let target = if current < maximum {
            current + 1
        } else if current > minimum {
            current - 1
        } else {
            return None;
        };
        (current.to_string(), f64::from(target), target.to_string())
    } else {
        let current = crate::generated::effective_trainrecipesettings_lr(
            &draft.workflows.train.request.recipe,
        );
        let constraint = crate::generated::constraint_workflowstrainrequestrecipelr();
        let minimum = constraint.minimum.unwrap_or(f64::MIN);
        let maximum = constraint.maximum.unwrap_or(f64::MAX);
        let step = 0.0001;
        let target = if minimum.is_finite() && current != minimum {
            minimum
        } else if current + step <= maximum {
            current + step
        } else if current - step >= minimum {
            current - step
        } else {
            return None;
        };
        (current.to_string(), target, target.to_string())
    };
    let selection_length = current_text.chars().count();
    (!target_text.is_empty() && selection_length > 0).then_some((
        target,
        target_text,
        selection_length,
    ))
}

/// Compare numbers within eight machine epsilons scaled by at least unit magnitude.
pub(super) fn same_numeric_value(left: f64, right: f64) -> bool {
    (left - right).abs() <= f64::EPSILON * left.abs().max(right.abs()).max(1.0) * 8.0
}

/// Anchor the Train dataset section during navigation checks.
pub(super) const TRAIN_CARD: &str = train::DATASET_CARD_ID;

/// Locate the shared compile and stop action.
pub(super) const COMPILE_DATASET: &str = train::COMPILE_DATASET_ID;

/// Find terminal dataset feedback in the progress region.
pub(super) const DATASET_STATUS: &str = COMPILE_PROGRESS;

/// Target the editable dataset directory before compilation.
pub(super) const DATASET_SOURCE: &str = train::DATASET_SOURCE_ID;

/// Identify the compiled artifact destination control.
pub(super) const COMPILED_DIRECTORY: &str = train::COMPILED_DIRECTORY_ID;

/// Locate the explicit size option after expanding compile settings.
pub(super) const COMPILE_DIMENSIONS: &str = train::COMPILE_DIMENSIONS_ID;

/// Target the editor for the training image resolution.
pub(super) const COMPILE_RESOLUTION: &str = train::COMPILE_RESOLUTION_ID;
/// Select letterbox resizing through keyboard activation.
const COMPILE_LETTERBOX: &str = "train.dataset.resize.letterbox";

/// Measure progress while native compilation remains active.
pub(super) const COMPILE_PROGRESS: &str = train::COMPILE_PROGRESS_ID;

/// Check directory browsing availability across benchmark choices.
pub(super) const DATASET_BROWSE: &str = train::DATASET_BROWSE_ID;

/// Identify the Train model section through its workflow composition.
pub(super) const TRAIN_MODEL_CARD: &str =
    crate::view::workflow::model_card::stable_id(crate::generated::FeatureId::Train);

/// Locate preparation feedback inside the model card.
pub(super) const TRAIN_MODEL_PROGRESS: &str =
    crate::view::workflow::model_card::progress_id(crate::generated::FeatureId::Train);

/// Traverse selector, chooser, divider, custom source, status and action in order.
pub(super) const TRAIN_MODEL_PARTS: [&str; 6] = [
    crate::view::workflow::model_card::TRAIN_SELECTOR_ID,
    crate::view::workflow::model_card::chooser_id(FeatureId::Train),
    crate::view::workflow::model_card::TRAIN_DIVIDER_ID,
    crate::view::workflow::model_card::TRAIN_CUSTOM_ID,
    crate::view::workflow::model_card::TRAIN_STATUS_ID,
    crate::view::workflow::model_card::TRAIN_ACTION_ID,
];

/// Target the control that enables benchmark dataset selection.
pub(super) const BENCHMARK_OVERRIDE: &str = train::BENCHMARK_OVERRIDE_ID;

/// Inspect appearance, typography, environment and the preferences scroll area.
pub(super) const SETTINGS_GROUPS: [&str; 4] = [
    "settings.group.appearance",
    "settings.group.typography",
    "settings.group.environment",
    crate::view::settings::PREFERENCES_SCROLL_ID,
];

/// Identify the scale slider track for browser dragging.
const SETTINGS_SCALE_TRACK: &str = "settings.ui_scale.track";

/// Target the settings checkbox governing workspace frame-rate display.
pub(super) const SETTINGS_SHOW_FPS: &str = "settings.show_fps";

/// Measure scale and four font-size controls in dialog order.
pub(super) const SETTINGS_NUMERIC_CONTROLS: [&str; 5] = [
    "settings.ui_scale",
    "settings.font_size",
    "settings.secondary_font_size",
    "settings.mono_font_size",
    "settings.text_input_font_size",
];

/// Locate the lower action area of the settings dialog.
pub(super) const SETTINGS_FOOTER: &str = "settings.footer";

/// Identify the open settings container for layout checks.
pub(super) const SETTINGS_MODAL: &str = "settings.modal";

/// Verify the reset action is present without applying it.
pub(super) const SETTINGS_RESET: &str = "settings.reset";

/// Dismiss settings through its stable close action.
pub(super) const SETTINGS_CLOSE: &str = "settings.close";

/// Locate the notification popup after the trigger opens it.
pub(super) const STATUS_PANEL: &str = crate::view::status::PANEL_ID;

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::{
        BenchmarkDatasetSelection, BenchmarkDatasetVariant as Dataset,
        CoconutValidation as Validation,
    };
    use crate::integration_control::Controller;
    use iced::futures::StreamExt;

    #[test]
    fn quiet_benchmark_settlement_advances_all_choices_and_arms_perceptual_handoff() {
        let capture = reporting::Capture::new(false);
        for baseline in [false, true] {
            for dataset in [Dataset::CocoCustom, Dataset::Coconut, Dataset::Coco] {
                for validation in [
                    Validation::Coconut,
                    Validation::Stock,
                    Validation::CoconutStock,
                ] {
                    let mut controller = Controller::new(
                        true,
                        false,
                        String::new(),
                        String::new(),
                        String::new(),
                        "quiet".into(),
                    );
                    assert!(controller.driver.running());
                    let original = BenchmarkDatasetSelection {
                        dataset,
                        validation,
                        ..crate::view::settings::installed_settings_model()
                            .draft
                            .unwrap()
                            .workflows
                            .train
                            .benchmarkselection
                    };
                    controller.lifecycle.benchmark_baseline = baseline;
                    controller.lifecycle.benchmark_selection = Some(original.clone());
                    let mut model = crate::view_model::test_support::bootstrapped();
                    let mut settings = crate::view::settings::SettingsModel::default();
                    let choices = [
                        (true, dataset, validation),
                        (true, Dataset::Coconut, validation),
                        (true, Dataset::Coconut, Validation::Stock),
                        (true, Dataset::Coconut, Validation::CoconutStock),
                        (true, Dataset::Coconut, Validation::Coconut),
                        (true, Dataset::CocoCustom, Validation::Coconut),
                        (true, Dataset::Coconut, Validation::Coconut),
                        (true, Dataset::Coconut, Validation::Coconut),
                        (true, Dataset::Coconut, validation),
                        (true, dataset, validation),
                        (baseline, dataset, validation),
                        (false, dataset, validation),
                    ];
                    controller.driver.phase = Phase::BenchmarkChoice(0);
                    for (index, (enabled, dataset, validation)) in choices.into_iter().enumerate() {
                        assert_eq!(controller.driver.phase, Phase::BenchmarkChoice(index));
                        settings.install(model.settings_snapshot.as_ref().unwrap());
                        drop(controller.lifecycle.advance_lifecycle(
                            &mut controller.driver,
                            &mut controller.widgets,
                            &model,
                            &settings,
                            1.0,
                            FeatureId::Train,
                        ));
                        // Real clicks/native replies are covered by packaged
                        // acceptance. Here settle the native result and exercise
                        // the ordinary lifecycle transition with reporting off.
                        controller.widgets.location_completed();
                        controller.driver.phase = Phase::AwaitBenchmarkChoice(index);
                        let snapshot = model.settings_snapshot.as_mut().unwrap();
                        if index != 7 {
                            snapshot.revision += 1;
                        }
                        let train = &mut snapshot.settingsstate.workflows.train;
                        train.compilebenchmarkdatasetoverride = !enabled;
                        train.benchmarkselection = BenchmarkDatasetSelection {
                            dataset,
                            validation,
                            ..original.clone()
                        };
                        settings.install(snapshot);
                        let waiting = controller.lifecycle.advance_lifecycle(
                            &mut controller.driver,
                            &mut controller.widgets,
                            &model,
                            &settings,
                            1.0,
                            FeatureId::Train,
                        );
                        assert!(iced_runtime::task::into_stream(waiting).is_none());
                        assert_eq!(controller.driver.phase, Phase::AwaitBenchmarkChoice(index));
                        let snapshot = model.settings_snapshot.as_mut().unwrap();
                        snapshot
                            .settingsstate
                            .workflows
                            .train
                            .compilebenchmarkdatasetoverride = enabled;
                        settings.install(snapshot);
                        let task = controller.lifecycle.advance_lifecycle(
                            &mut controller.driver,
                            &mut controller.widgets,
                            &model,
                            &settings,
                            1.0,
                            FeatureId::Train,
                        );
                        if index == 11 {
                            assert_eq!(controller.driver.phase, Phase::PerceptualControl(0));
                            assert!(controller.widgets.location_pending());
                            let mut actions = iced_runtime::task::into_stream(task).unwrap();
                            let mut located = 0;
                            while let Some(action) =
                                iced::futures::executor::block_on(actions.next())
                            {
                                match action {
                                    iced_runtime::Action::Widget(operation) => {
                                        let _ = operation.finish();
                                    }
                                    iced_runtime::Action::Output(RootMessage::Integration(
                                        crate::integration_control::Message::Scoped {
                                            message, ..
                                        },
                                    )) => {
                                        let crate::integration_control::Message::Located {
                                            control,
                                            ..
                                        } = *message
                                        else {
                                            panic!(
                                                "handoff must locate the first perceptual control"
                                            );
                                        };
                                        assert_eq!(
                                            control,
                                            perceptual_control_id(
                                                0,
                                                controller.lifecycle.perceptual_baseline[2]
                                            )
                                        );
                                        located += 1;
                                    }
                                    _ => panic!("unexpected perceptual handoff task"),
                                }
                            }
                            assert_eq!(located, 1);
                            assert_eq!(
                                controller.lifecycle.perceptual_baseline,
                                perceptual_control_values(
                                    &settings.draft.as_ref().unwrap().workflows.train,
                                ),
                            );
                        } else {
                            assert_eq!(controller.driver.phase, Phase::BenchmarkChoice(index + 1));
                            assert!(!controller.widgets.location_pending());
                            let mut actions = iced_runtime::task::into_stream(task).unwrap();
                            let Some(iced_runtime::Action::Output(RootMessage::Integration(
                                crate::integration_control::Message::Scoped {
                                    generation,
                                    receipt: None,
                                    message,
                                },
                            ))) = iced::futures::executor::block_on(actions.next())
                            else {
                                panic!("settlement must continue without passive measurements");
                            };
                            assert_eq!(generation, controller.driver.generation);
                            assert!(matches!(
                                *message,
                                crate::integration_control::Message::Advance
                            ));
                            assert!(iced::futures::executor::block_on(actions.next()).is_none());
                        }
                        if index >= 10 {
                            assert_eq!(
                                settings
                                    .draft
                                    .as_ref()
                                    .unwrap()
                                    .workflows
                                    .train
                                    .benchmarkselection,
                                original,
                            );
                        }
                        assert!(controller.driver.reporting.state_is_absent());
                        assert!(capture.records().is_empty());
                    }
                }
            }
        }
    }
}
