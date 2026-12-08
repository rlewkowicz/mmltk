use crate::fluent_theme::Element;
use crate::generated::FeatureId;
use crate::view::shared::status_text;
pub use crate::view::workflow::output::Message;
use crate::view_model::ApplicationModel;
pub fn view<'a>(
    model: &'a ApplicationModel,
    settings: &'a crate::view::settings::SettingsModel,
) -> Element<'a, Message> {
    let facts = model
        .workflow
        .training
        .as_ref()
        .filter(|_| model.workflow.output.saved().is_none())
        .map(|snapshot| &snapshot.local.output);
    let mut content =
        crate::view::workflow::output::content(FeatureId::Train, model, settings, facts);
    if let Some(run) = model
        .workflow
        .output
        .run()
        .and_then(|opened| opened.run.as_ref())
        && !run.runid.is_empty()
    {
        content = content.push(status_text(format!(
            "{} · {:?} weights",
            run.runid, run.evaluatedweights
        )));
    }
    let deployment = if model.workflow.output.saved().is_some() {
        model
            .workflow
            .output
            .run()
            .and_then(|opened| opened.deployment.as_ref())
    } else {
        model
            .workflow
            .training
            .as_ref()
            .and_then(|snapshot| snapshot.sources.deployment.as_ref())
    };
    if let Some(result) = deployment {
        let status = match result.status {
            crate::generated::TrainingDeploymentStatus::Pending
                if model.workflow.output.saved().is_some()
                    || model
                        .workflow
                        .training
                        .as_ref()
                        .is_some_and(|snapshot| !snapshot.local.active) =>
            {
                "Pending (no terminal result recorded)"
            }
            crate::generated::TrainingDeploymentStatus::Pending => "Pending",
            crate::generated::TrainingDeploymentStatus::Deployed => "Deployed",
            crate::generated::TrainingDeploymentStatus::Failed => "Failed",
            crate::generated::TrainingDeploymentStatus::Cancelled => "Cancelled",
        };
        let precision = crate::view::shared::deployment::precision_label(result.precision);
        content = content.push(
            iced::widget::container(status_text(format!(
                "Selected model deployment · {precision} · {status}"
            )))
            .id("train.output.deployment"),
        );
        if !result.onnxpath.is_empty() {
            content = content.push(status_text(crate::view::shared::deployment::provenance(
                result.artifact.as_ref(),
            )));
        }
        for path in [&result.onnxpath, &result.enginepath, &result.detail] {
            if !path.is_empty() {
                content = content.push(status_text(path.as_str()));
            }
        }
    }
    let record = if model.workflow.output.saved().is_some() {
        model
            .workflow
            .output
            .page()
            .and_then(|page| page.records.last())
    } else {
        model
            .workflow
            .training
            .as_ref()
            .and_then(|snapshot| snapshot.metrics.as_ref())
    };
    if let Some(record) = record {
        for (label, path) in [
            ("Full checkpoint", &record.progress.fullcheckpointpath),
            ("Selected / epoch weights", &record.progress.checkpointpath),
        ] {
            if !path.is_empty() {
                content = content.push(status_text(format!("{label}: {path}")));
            }
        }
    }
    crate::view::shared::identified(
        "train.card.output",
        crate::view::shared::card("Output", "", content),
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated;

    fn count(tree: &iced::advanced::widget::Tree) -> usize {
        1 + tree.children.iter().map(count).sum::<usize>()
    }

    fn output_nodes(model: &ApplicationModel) -> usize {
        let settings = crate::view::settings::installed_settings_model();
        let mut output = view(model, &settings);
        let mut tree = iced::advanced::widget::Tree::new(&output);
        tree.diff(&mut output);
        count(&tree)
    }

    #[test]
    fn output_facts_follow_live_and_saved_records_and_omit_empty_paths() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let baseline = output_nodes(&model);
        let status_nodes = {
            let mut element: Element<'_, Message> = status_text("fact").into();
            let mut tree = iced::advanced::widget::Tree::new(&element);
            tree.diff(&mut element);
            count(&tree)
        };
        let mut live = crate::view::metrics::tests::record();
        model.workflow.training.as_mut().unwrap().metrics = Some(live.clone());
        assert_eq!(output_nodes(&model), baseline);
        live.progress.fullcheckpointpath = "/live/full.pt".into();
        model.workflow.training.as_mut().unwrap().metrics = Some(live.clone());
        assert_eq!(output_nodes(&model), baseline + status_nodes);
        live.progress.checkpointpath = "/live/selected.pt".into();
        model.workflow.training.as_mut().unwrap().metrics = Some(live);
        assert_eq!(output_nodes(&model), baseline + 2 * status_nodes);
        let configuration = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .train
            .request
            .clone();
        for weights in [
            generated::EvaluatedWeights::Ordinary,
            generated::EvaluatedWeights::Ema,
        ] {
            let mut opened =
                crate::view_model::test_support::saved_training_run(configuration.clone());
            opened.run.as_mut().unwrap().evaluatedweights = weights;
            model.workflow.output.select_saved(opened.directory.clone());
            model.workflow.output.saved_mut().unwrap().run = Some(opened);
            // Only saved identity is visible; live checkpoint paths cannot leak.
            assert_eq!(output_nodes(&model), baseline + status_nodes);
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
                assert_eq!(
                    output_nodes(&model),
                    baseline
                        + status_nodes
                            * (1 + usize::from(!full.is_empty())
                                + usize::from(!selected.is_empty()))
                );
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
            assert_eq!(output_nodes(&model), baseline);
        }
        model.workflow.output.live();
        assert_eq!(output_nodes(&model), baseline + 2 * status_nodes);
        let failure = generated::TrainingDeployment {
            status: generated::TrainingDeploymentStatus::Failed,
            precision: generated::DeploymentPrecision::Float16,
            artifact: None,
            onnxpath: "/saved/selected.onnx".into(),
            enginepath: String::new(),
            detail: "TensorRT build failed".into(),
        };
        model.workflow.training.as_mut().unwrap().sources.deployment = Some(failure.clone());
        assert_eq!(output_nodes(&model), baseline + 6 * status_nodes + 1);
        let mut opened = crate::view_model::test_support::saved_training_run(configuration);
        opened.deployment = Some(failure);
        model.workflow.output.select_saved(opened.directory.clone());
        model.workflow.output.saved_mut().unwrap().run = Some(opened);
        assert_eq!(output_nodes(&model), baseline + 5 * status_nodes + 1);
    }
}
