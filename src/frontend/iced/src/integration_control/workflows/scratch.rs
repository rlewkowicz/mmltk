//! Rendered scratch initialization and source-independent saved-session Resume.
use super::{Step, completed, control, primary};
use crate::generated::*;
use crate::integration_control::pixel_checks::ProbeOutcome;
use crate::integration_control::{Driver, Phase, reporting, widget_ops};
use crate::message::Message as RootMessage;
use crate::view::settings::SettingsModel;
use crate::view_model::ApplicationModel;
use iced::{Rectangle, Task};

/// Drive scratch training through checkpoint publication, source removal and saved-session resume.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Stage {
    /// Open training before recording initial checkbox and continuation controls.
    Page,
    /// Measure one control against the theme for this initialization mode.
    Pixels(
        /// Select the initial, scratch, saved output or saved model state.
        u8,
        /// Choose the scratch checkbox, custom weights action or resume control.
        u8,
    ),
    /// Await browser confirmation of the expected control appearance.
    AwaitPixels(
        /// Match the pending initialization state to its canvas result.
        u8,
        /// Identify the particular control being sampled in this state.
        u8,
    ),
    /// Change initialization through the training scratch checkbox.
    Toggle(
        /// Use stage one to enable scratch initialization.
        u8,
    ),
    /// Require canonical model selection and transfer mode with weights, resume and class layout
    /// paths cleared.
    Mode(
        /// Expected initialization state for the following control checks.
        u8,
    ),
    /// Request encoder preparation with scratch initialization enabled.
    Prepare,
    /// Check encoder provenance and require an empty detector class layout.
    Prepared,
    /// Launch training after the scratch model becomes runnable.
    Start,
    /// Wait for optimizer progress and a published full checkpoint while still active.
    Training,
    /// Cancel the run after capturing its resumable checkpoint.
    Stop,
    /// Require cancellation of the same generation and retention of both checkpoint paths.
    Stopped,
    /// Wait for the external fixture to remove the original source.
    AwaitMutation,
    /// Continue through saved output selection after removal is acknowledged.
    SourceRemoved,
    /// Open the training output directory picker.
    BrowseOutput,
    /// Verify a resumable saved run with encoder lineage before checking its controls.
    InspectOutput,
    /// Choose the saved output directory from the picker.
    PickOutput(
        /// Distinguish reopening completed results from the initial continuation selection.
        bool,
    ),
    /// Accept the saved output only after descending from the picker root.
    ConfirmOutput(
        /// Inspect final results when set or verify the original saved continuation otherwise.
        bool,
    ),
    /// Choose the saved model file for the second continuation route.
    PickModel,
    /// Confirm the model file through the native picker.
    ConfirmModel,
    /// Open custom model selection after checking the directory-based continuation.
    Browse,
    /// Require the saved model to restore a transferable, resumable checkpoint with encoder
    /// provenance.
    Inspect,
    /// Select weight transfer before returning to resume mode.
    Transfer,
    /// Wait for the continuation model to confirm transfer selection.
    Transferred,
    /// Reactivate resume from the saved checkpoint.
    Resume,
    /// Preserve visible saved evaluation history and start the restored session.
    StartResume,
    /// Require newer successful training that extends the same session's evaluation history.
    Resuming,
    /// Reopen saved output after the resumed run completes.
    BrowseResults,
    /// Match the newly opened run's selection and deployment against completed training.
    SavedSelection,
}
/// Retain the original checkpoint and chart history across both continuation routes.
#[derive(Default)]
pub(in crate::integration_control) struct State {
    /// Full checkpoint path published before the bounded stop.
    checkpoint: String,
    /// Run identifier that must survive source removal and resumed training.
    session: String,
    /// First and last plotted validation steps paired with their segment identifiers before
    /// resuming.
    saved_evaluations: [(i64, u64); 2],
    /// Training generation stopped before the continuation exercise.
    generation: u64,
    /// Require a newer saved-output opening after resume completes.
    previous_open: u64,
    /// Accumulate twelve successful control checks across four initialization states.
    pixels: u16,
    /// Resolve the browser comparison palette from the currently selected theme.
    #[cfg(target_arch = "wasm32")]
    dark: bool,
}
/// Schedule the next scratch training or continuation stage.
fn phase(driver: &mut Driver, stage: Stage) -> Task<RootMessage> {
    driver.advance_to(Phase::Workflows(Step::Scratch(stage)))
}
/// Choose the initialization control by its position in the three-control pass.
fn pixel_control(index: u8) -> &'static str {
    match index {
        0 => crate::view::train::FROM_SCRATCH_ID,
        1 => crate::view::workflow::model_card::TRAIN_CUSTOM_ID,
        _ => crate::view::train::RESUME_ID,
    }
}
impl State {
    // CLEANUP-OFF: Only method-signature boilerplate matches; the independent workflow state machines have distinct parameters and behavior.
    /// Advance setup, checkpoint and resume checks against native state and rendered metrics.
    pub(super) fn advance(
        &mut self,
        widgets: &mut widget_ops::RevealState,
        driver: &mut Driver,
        stage: Stage,
        model: &ApplicationModel,
        settings: &SettingsModel,
        router: &crate::view::router::Router,
    ) -> Task<RootMessage> {
        // CLEANUP-ON
        let draft = some_or_wait!(settings.draft.as_ref());
        let train = &draft.workflows.train;
        let metrics = router.train.metrics();
        let settled = !settings.has_local_edits();
        match stage {
            Stage::Page => control(
                widgets,
                driver,
                crate::view::navigation::stable_id(FeatureId::Train),
            ),
            Stage::Pixels(_, index) if router.active() == FeatureId::Train && settled => {
                #[cfg(target_arch = "wasm32")]
                {
                    self.dark = draft.ui.darkmode;
                }
                control(widgets, driver, pixel_control(index))
            }
            Stage::Toggle(_) if settled && model.settings_edit_available() => {
                control(widgets, driver, crate::view::train::FROM_SCRATCH_ID)
            }
            Stage::Mode(index) if settled && train.request.fromscratch == (index == 1) => {
                if train.modelsource != ModelSelectionSource::Canonical
                    || !train.request.weightspath.is_empty()
                    || !train.request.resumepath.is_empty()
                    || !train.request.classlayoutpath.is_empty()
                    || model.workflow.train_continuation.mode
                        != crate::view_model::ContinuationMode::Transfer
                {
                    return driver.fail_task(
                        "Scratch checkbox retained a conflicting detector or Resume selection",
                    );
                }
                phase(driver, Stage::Pixels(index, 0))
            }
            Stage::Prepare
                if settled && model.model_selection_available(draft, FeatureId::Train) =>
            {
                control(
                    widgets,
                    driver,
                    crate::view::workflow::model_card::TRAIN_ACTION_ID,
                )
            }
            Stage::Prepared
                if settled && model.model_selection_matches(draft, FeatureId::Train) =>
            {
                let selection = &model.model_snapshot.as_ref().unwrap().selection;
                let Some(lineage) = selection.encoderpretraining.as_ref() else {
                    return driver
                        .fail_task("Scratch preparation lost canonical encoder provenance");
                };
                if !selection.key.fromscratch
                    || selection.classlayout.outputcount != 0
                    || selection.trainingconfig.as_ref().is_none_or(|config| {
                        config.numclasses != 0 || !config.keypointsperclass.is_empty()
                    })
                {
                    return driver.fail_task("Base encoder was prepared as a pretrained detector");
                }
                reporting::record!(
                    "integration.scratch.prepared",
                    &selection.artifact,
                    &lineage.sha256,
                    [
                        model.model_snapshot.as_ref().unwrap().generation as f64,
                        1.0,
                        selection.classlayout.outputcount as f64,
                        0.0,
                    ],
                );
                completed("scratch-prepared", [0.0; 4]);
                phase(driver, Stage::Start)
            }
            Stage::Start | Stage::StartResume
                if settled && model.compute_start_available(draft, FeatureId::Train) =>
            {
                if stage == Stage::StartResume {
                    let output = &model.workflow.output;
                    if output.page().is_none_or(|page| page.more) && model.training_family_pending()
                    {
                        return Task::none();
                    }
                    let Some(span) = metrics.evaluation_span() else {
                        return driver
                            .fail_task("Saved training charts have no validation measurements");
                    };
                    if !metrics.retained_run_facts().0
                        || metrics.visible_plot(None).is_none()
                        || output
                            .run()
                            .and_then(|opened| opened.run.as_ref())
                            .is_none_or(|run| run.runid != self.session)
                    {
                        return driver.fail_task("Resume did not present the saved training run");
                    }
                    self.saved_evaluations = span;
                }
                control(widgets, driver, primary(FeatureId::Train))
            }
            Stage::Training => {
                let snapshot = some_or_wait!(model.workflow.training.as_ref());
                if let Some(record) = snapshot.metrics.as_ref()
                    && !record.progress.fullcheckpointpath.is_empty()
                    && record.progress.globaloptimizerstep > 0
                {
                    if !snapshot.local.active {
                        return driver.fail_task(
                            "Scratch fixture finished before the bounded Stop checkpoint",
                        );
                    }
                    self.checkpoint = record.progress.fullcheckpointpath.clone();
                    self.session.clone_from(&record.runid);
                    self.generation = snapshot.local.generationfrontier;
                    return phase(driver, Stage::Stop);
                }
                Task::none()
            }
            Stage::Stop if model.compute_stop_available(FeatureId::Train) => {
                control(widgets, driver, primary(FeatureId::Train))
            }
            Stage::Stopped
                if model.workflow.training.as_ref().is_some_and(|snapshot| {
                    !snapshot.local.active
                        && snapshot.local.generationfrontier == self.generation
                        && snapshot.local.terminal.outcome == ComputeOperationOutcome::Cancelled
                }) =>
            {
                let snapshot = model.workflow.training.as_ref().unwrap();
                if train.request.fromscratch
                    || train.request.weightspath != self.checkpoint
                    || train.request.resumepath != self.checkpoint
                {
                    return driver
                        .fail_task("Stop did not retain the latest published training session");
                }
                reporting::record!(
                    "integration.scratch.fresh-session",
                    &self.checkpoint,
                    &snapshot.local.output.directory,
                    [self.generation as f64, 1.0, 0.0, 0.0],
                );
                completed("scratch-stopped", [self.generation as f64, 0.0, 0.0, 0.0]);
                phase(driver, Stage::AwaitMutation)
            }
            Stage::SourceRemoved => phase(driver, Stage::BrowseOutput),
            Stage::BrowseOutput | Stage::BrowseResults
                if settled && model.settings_edit_available() =>
            {
                control(widgets, driver, "train.output.browse")
            }
            Stage::Browse if settled && model.settings_edit_available() => control(
                widgets,
                driver,
                crate::view::workflow::model_card::TRAIN_CUSTOM_ID,
            ),
            Stage::PickOutput(_) => super::picker_entry(widgets, driver, model, "saved-output"),
            Stage::PickModel => super::picker_entry(widgets, driver, model, "saved-model.pt"),
            Stage::ConfirmOutput(_)
                if model.dialog_browse_available()
                    && model
                        .file_dialog
                        .as_ref()
                        .and_then(|s| s.page.as_ref())
                        .is_some_and(|p| p.location != p.root) =>
            {
                control(widgets, driver, "dialog.file.select")
            }
            Stage::ConfirmModel if model.dialog_browse_available() => {
                control(widgets, driver, "dialog.file.select")
            }
            Stage::Inspect | Stage::InspectOutput
                if settled
                    && (stage != Stage::Inspect
                        || train.request.weightspath != self.checkpoint)
                    && (stage != Stage::InspectOutput
                        || model
                            .workflow
                            .output
                            .saved()
                            .is_some_and(|saved| saved.continuation_selected))
                    && model.workflow.train_continuation.matches(train)
                    && model
                        .workflow
                        .train_continuation
                        .checkpoint()
                        .is_some_and(|checkpoint| checkpoint.resumable) =>
            {
                let checkpoint = model.workflow.train_continuation.checkpoint().unwrap();
                if train.request.fromscratch
                    || checkpoint.path != self.checkpoint
                    || checkpoint.encoderpretraining.is_none()
                    || checkpoint.transferable != (stage == Stage::Inspect)
                    || (stage == Stage::InspectOutput
                        && model.model_selection_available(draft, FeatureId::Train))
                    || model.workflow.train_continuation.mode
                        != crate::view_model::ContinuationMode::Resume
                    || (stage == Stage::Inspect && train.request.weightspath == checkpoint.path)
                {
                    return driver
                        .fail_task("Scratch-origin Resume lost its saved source or lineage");
                }
                phase(
                    driver,
                    Stage::Pixels(if stage == Stage::InspectOutput { 2 } else { 3 }, 0),
                )
            }
            Stage::Transfer => control(widgets, driver, crate::view::train::TRANSFER_ID),
            Stage::Transferred
                if model.workflow.train_continuation.mode
                    == crate::view_model::ContinuationMode::Transfer =>
            {
                phase(driver, Stage::Resume)
            }
            Stage::Resume => control(widgets, driver, crate::view::train::RESUME_ID),
            Stage::Resuming
                if model.workflow.training.as_ref().is_some_and(|snapshot| {
                    !snapshot.local.active
                        && snapshot.local.generationfrontier > self.generation
                        && snapshot.local.terminal.outcome == ComputeOperationOutcome::Succeeded
                }) =>
            {
                let snapshot = model.workflow.training.as_ref().unwrap();
                let Some(record) = snapshot.metrics.as_ref() else {
                    return driver.fail_task("Resume completed without session evidence");
                };
                if snapshot.sources.deployment.is_some() || snapshot.sources.selected.is_none() {
                    return driver
                        .fail_task("Resume must publish the selection without exporting it");
                }
                let [first, (step, segment)] = self.saved_evaluations;
                if record.runid != self.session
                    || metrics.retained_run_facts().0
                    || metrics.visible_plot(None).is_none()
                    || metrics
                        .evaluation_span()
                        .is_none_or(|[start, (end, attempt)]| {
                            start != first || end <= step || attempt == segment
                        })
                {
                    return driver.fail_task("Current charts did not retain and extend saved validation measurements across Resume");
                }
                if train.request.fromscratch
                    || train.request.weightspath != record.progress.fullcheckpointpath
                    || train.request.resumepath != record.progress.fullcheckpointpath
                    || record.progress.fullcheckpointpath.is_empty()
                    || self.pixels != 0x0fff
                {
                    return driver
                        .fail_task("Resume lost restored inputs or rendered control evidence");
                }
                reporting::record!(
                    "integration.scratch.resumed-session",
                    &record.progress.fullcheckpointpath,
                    &snapshot.local.output.directory,
                    [
                        snapshot.local.generationfrontier as f64,
                        record.progress.globaloptimizerstep as f64,
                        0.0,
                        0.0,
                    ],
                );
                completed(
                    "scratch-resumed",
                    [snapshot.local.generationfrontier as f64, 0.0, 0.0, 0.0],
                );
                self.previous_open = model
                    .workflow
                    .output
                    .run()
                    .map_or(0, |opened| opened.generation);
                phase(driver, Stage::BrowseResults)
            }
            Stage::SavedSelection if settled => {
                let opened = some_or_wait!(
                    model
                        .workflow
                        .output
                        .run()
                        .filter(|opened| opened.generation > self.previous_open)
                );
                let snapshot = model.workflow.training.as_ref().unwrap();
                if opened.selected != snapshot.sources.selected
                    || opened.deployment != snapshot.sources.deployment
                {
                    return driver.fail_task(
                        "Saved training output differs from the completed selection and deployment",
                    );
                }
                control(widgets, driver, "train.card.output")
            }
            _ => Task::none(),
        }
    }
    /// Dispatch a measured click or theme-aware sample and reject absent required controls.
    pub(super) fn located(
        &mut self,
        driver: &mut Driver,
        stage: Stage,
        _control: &str,
        bounds: Rectangle,
    ) {
        if bounds.width <= 0.0 || bounds.height <= 0.0 {
            driver.fail("Required scratch workflow control is absent");
            return;
        }
        if stage == Stage::SavedSelection {
            driver.phase = Phase::Complete;
            return;
        }
        let input = crate::presentation_surface::physical_bounds(bounds, driver.input_scale);
        if let Stage::Pixels(stage, index) = stage {
            driver.phase = Phase::Workflows(Step::Scratch(Stage::AwaitPixels(stage, index)));
            #[cfg(target_arch = "wasm32")]
            {
                let Some(mut output) = crate::integration_control::probe::scenario_output() else {
                    driver.fail("Scratch canvas observer is unavailable");
                    return;
                };
                output.receipt = None;
                output.probe = None;
                let callback = crate::integration_control::pixel_checks::pixel_result_callback(
                    move |outcome| {
                        output.send(crate::integration_control::Message::ScratchPixels {
                            stage,
                            index,
                            outcome,
                        });
                    },
                );
                let theme = crate::fluent_theme::app_theme(self.dark);
                let tokens = theme.tokens();
                let palette = [
                    tokens.compound_brand_background,
                    tokens.neutral_stroke_accessible,
                    tokens.neutral_background1,
                    tokens.neutral_foreground1,
                    tokens.neutral_background_disabled,
                    tokens.neutral_foreground_disabled,
                    tokens.neutral_background1_selected,
                    tokens.brand_foreground1,
                ]
                .map(iced::Color::into_rgba8);
                crate::integration_control::scratch_pixels_js(
                    _control,
                    &[
                        input.x as f64,
                        input.y as f64,
                        input.width as f64,
                        input.height as f64,
                    ],
                    palette.as_flattened(),
                    stage,
                    index,
                    &callback,
                );
            }
            return;
        }
        let next = match stage {
            Stage::Page => Stage::Pixels(0, 0),
            Stage::Toggle(index) => Stage::Mode(index),
            Stage::Prepare => Stage::Prepared,
            Stage::Start => Stage::Training,
            Stage::Stop => Stage::Stopped,
            Stage::BrowseOutput => Stage::PickOutput(false),
            Stage::BrowseResults => Stage::PickOutput(true),
            Stage::PickOutput(results) => Stage::ConfirmOutput(results),
            Stage::ConfirmOutput(results) => {
                if results {
                    Stage::SavedSelection
                } else {
                    Stage::InspectOutput
                }
            }
            Stage::Browse => Stage::PickModel,
            Stage::PickModel => Stage::ConfirmModel,
            Stage::ConfirmModel => Stage::Inspect,
            Stage::Transfer => Stage::Transferred,
            Stage::Resume => Stage::StartResume,
            Stage::StartResume => Stage::Resuming,
            _ => {
                driver.fail("Unexpected scratch workflow input");
                return;
            }
        };
        driver.phase = Phase::Workflows(Step::Scratch(next));
        if !widget_ops::click(input) {
            driver.fail("Scratch workflow pointer dispatch failed");
        }
    }
    /// Record positive matched evidence for the awaited control and proceed through all twelve
    /// checks.
    pub(in crate::integration_control) fn pixels(
        &mut self,
        driver: &mut Driver,
        stage: u8,
        index: u8,
        outcome: ProbeOutcome,
    ) {
        if driver.phase != Phase::Workflows(Step::Scratch(Stage::AwaitPixels(stage, index))) {
            return;
        }
        if !matches!(outcome, ProbeOutcome::Observed(sampled, visible) if sampled > 0 && visible > 0)
        {
            driver.fail("Scratch controls did not produce the required checkbox and disabled-control pixels");
            return;
        }
        self.pixels |= 1 << (stage * 3 + index);
        driver.phase = Phase::Workflows(Step::Scratch(if index < 2 {
            Stage::Pixels(stage, index + 1)
        } else {
            match stage {
                0 => Stage::Toggle(1),
                1 => Stage::Prepare,
                2 => Stage::Browse,
                _ => Stage::Transfer,
            }
        }));
    }
}
