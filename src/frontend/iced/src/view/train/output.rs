use crate::fluent_theme::Element;
use crate::generated::{FeatureId, TrainingDeployment, TrainingRecord, TrainingRun};
use crate::studio::train_output;
use crate::view::shared::deployment::{precision_label, provenance};
pub use crate::view::workflow::output::Message;
use crate::view::workflow::output::WorkflowOutput;
use crate::view_model::ApplicationModel;

/// Presents the selected training run's deployment and most recent available record.
pub(crate) struct TrainingOutput<'a> {
    /// Run metadata from the opened output when present.
    pub(crate) run: Option<&'a TrainingRun>,
    /// Deployment result from the selected saved or live source.
    pub(crate) deployment: Option<Deployment<'a>>,
    /// Last record of the selected history page or current live metrics.
    pub(crate) record: Option<&'a TrainingRecord>,
}

/// Summarizes a training deployment's status and artifact precision.
pub(crate) struct Deployment<'a> {
    /// Borrowed native deployment result for this output.
    pub(crate) result: &'a TrainingDeployment,
    /// Whether viewing a saved output or an inactive live run.
    pub(crate) inactive: bool,
    /// Short caption for the reported deployment precision.
    pub(crate) precision: &'static str,
    /// Artifact recipe and calibration details when an ONNX path is present.
    pub(crate) provenance: String,
}

/// Render output controls and source-matched artifacts, forwarding automatic naming and browse
/// requests.
pub fn view<'a>(
    model: &'a ApplicationModel,
    settings: &'a crate::view::settings::SettingsModel,
) -> Element<'a, Message> {
    let source = &model.workflow.output;
    let saved = source.saved().is_some();
    let live = model.workflow.training.as_ref().filter(|_| !saved);
    let opened = source.run();
    let output = WorkflowOutput::new(
        FeatureId::Train,
        model,
        settings,
        live.map(|snapshot| &snapshot.local.output),
    );
    let result = if saved {
        opened.and_then(|run| run.deployment.as_ref())
    } else {
        live.and_then(|snapshot| snapshot.sources.deployment.as_ref())
    };
    let training = TrainingOutput {
        run: opened.and_then(|opened| opened.run.as_ref()),
        deployment: result.map(|result| Deployment {
            result,
            inactive: saved || live.is_some_and(|snapshot| !snapshot.local.active),
            precision: precision_label(result.precision),
            provenance: if result.onnxpath.is_empty() {
                String::new()
            } else {
                provenance(result.artifact.as_ref())
            },
        }),
        record: if saved {
            source.page().and_then(|page| page.records.last())
        } else {
            live.and_then(|snapshot| snapshot.metrics.as_ref())
        },
    };
    let target = output.target;
    train_output::view(&train_output::State::default(), &output, &training).map(move |action| {
        match action {
            train_output::Action::OutputAuto(value) => Message::Auto(value),
            train_output::Action::OutputBrowse => Message::Browse(target),
        }
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated;

    #[test]
    fn output_facts_follow_live_and_saved_records_and_omit_empty_paths() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let renderer = crate::test_support::widgets::renderer();
        let settings = crate::view::settings::installed_settings_model();
        let check = |model: &ApplicationModel, facts: &[&str]| {
            let card = crate::gui_inspector::Snapshot::inspect(
                view(model, &settings),
                &renderer,
                iced::Size::new(512.0, 640.0),
            );
            let mut text = card.texts();
            assert_eq!(
                text.by_ref().take(3).collect::<Vec<_>>(),
                ["Output", "Auto output", "Browse output"]
            );
            assert_eq!(text.collect::<Vec<_>>(), facts);
        };
        check(&model, &[]);
        let live_paths = [
            "Full checkpoint: /live/full.pt",
            "Selected / epoch weights: /live/selected.pt",
        ];
        let mut live = crate::view::metrics::tests::record();
        model.workflow.training.as_mut().unwrap().metrics = Some(live.clone());
        check(&model, &[]);
        live.progress.fullcheckpointpath = "/live/full.pt".into();
        model.workflow.training.as_mut().unwrap().metrics = Some(live.clone());
        check(&model, &live_paths[..1]);
        live.progress.checkpointpath = "/live/selected.pt".into();
        model.workflow.training.as_mut().unwrap().metrics = Some(live);
        check(&model, &live_paths);
        let configuration = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .train
            .request
            .clone();
        for (weights, identity) in [
            (
                generated::EvaluatedWeights::Ordinary,
                "saved · Ordinary weights",
            ),
            (generated::EvaluatedWeights::Ema, "saved · Ema weights"),
            (generated::EvaluatedWeights::Soup, "saved · Soup weights"),
        ] {
            let mut opened =
                crate::view_model::test_support::saved_training_run(configuration.clone());
            opened.run.as_mut().unwrap().evaluatedweights = weights;
            model.workflow.output.select_saved(opened.directory.clone());
            model.workflow.output.saved_mut().unwrap().run = Some(opened);
            // Only saved identity is visible; live checkpoint paths cannot leak.
            check(&model, &[identity]);
            for (full, selected) in [
                ("", ""),
                ("/saved/full.pt", ""),
                ("", "/saved/selected.pt"),
                ("/saved/full.pt", "/saved/selected.pt"),
            ] {
                let mut record = crate::view::metrics::tests::record();
                record.progress.fullcheckpointpath = full.into();
                record.progress.checkpointpath = selected.into();
                model.workflow.output.saved_mut().unwrap().page =
                    Some(generated::TrainingHistoryPage {
                        generation: 3,
                        nextcursor: 1,
                        more: false,
                        records: vec![record],
                    });
                let mut expected = vec![identity];
                if !full.is_empty() {
                    expected.push("Full checkpoint: /saved/full.pt");
                }
                if !selected.is_empty() {
                    expected.push("Selected / epoch weights: /saved/selected.pt");
                }
                check(&model, &expected);
            }
            let saved = model.workflow.output.saved_mut().unwrap();
            saved
                .run
                .as_mut()
                .unwrap()
                .run
                .as_mut()
                .unwrap()
                .runid
                .clear();
            saved.page = None;
            check(&model, &[]);
        }
        model.workflow.output.live();
        check(&model, &live_paths);
        let failure = generated::TrainingDeployment {
            status: generated::TrainingDeploymentStatus::Failed,
            precision: generated::DeploymentPrecision::Float16,
            artifact: None,
            onnxpath: "/saved/selected.onnx".into(),
            enginepath: String::new(),
            detail: "TensorRT build failed".into(),
        };
        model.workflow.training.as_mut().unwrap().sources.deployment = Some(failure.clone());
        let failure_details = [
            "Selected model deployment · FP16 · Failed",
            "Artifact precision · provenance unavailable",
            "/saved/selected.onnx",
            "TensorRT build failed",
        ];
        check(&model, &[&failure_details[..], &live_paths].concat());
        let mut opened = crate::view_model::test_support::saved_training_run(configuration);
        opened.deployment = Some(failure);
        model.workflow.output.select_saved(opened.directory.clone());
        model.workflow.output.saved_mut().unwrap().run = Some(opened);
        check(
            &model,
            &[&["saved · Ordinary weights"][..], &failure_details].concat(),
        );
    }
}
