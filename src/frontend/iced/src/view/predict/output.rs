use crate::fluent_theme::Element;
use crate::generated::{
    FeatureId, PredictViewState, PredictionSourceInspection, SourceKind,
    settings_access::PredictDraft,
};
use crate::studio::prediction_output;
use crate::view::settings::{EditCadence, SettingsModel};
use crate::view_model::ApplicationModel;

pub(crate) use prediction_output::Action;
pub fn matching_count(
    model: &crate::view_model::ApplicationModel,
    draft: &crate::generated::PredictViewState,
) -> Option<u64> {
    model.predict_snapshot.as_ref().and_then(|snapshot| {
        let inspected = &snapshot.inspection;
        (!inspected.active
            && inspected.path == draft.source.compiledpath
            && inspected.count > 0
            && inspected.error.is_empty())
        .then_some(inspected.count)
    })
}
// Called by the ordinary application update path after native state and local
// edits settle. Rendering only reads the canonical draft.
pub fn settle_total(
    model: &crate::view_model::ApplicationModel,
    settings: &mut crate::view::settings::SettingsModel,
) -> Result<Option<crate::view::settings::EditSchedule>, String> {
    let Some(draft) = settings
        .draft
        .as_ref()
        .map(|draft| &draft.workflows.predict)
    else {
        return Ok(None);
    };
    if draft.source.kind != SourceKind::CompiledDataset {
        return Ok(None);
    }
    let Some(count) = matching_count(model, draft) else {
        return Ok(None);
    };
    if draft.saving.compiledtotal <= count {
        return Ok(None);
    }
    settings
        .edit(EditCadence::Immediate, |state| {
            crate::generated::edit_workflowspredictsavingcompiledtotal(state, count)
        })
        .map(Some)
}
pub(crate) struct PredictionSaving<'a> {
    pub(crate) draft: Option<&'a PredictViewState>,
    pub(crate) video: bool,
    pub(crate) counted: bool,
    pub(crate) limit: u64,
    pub(crate) counting: bool,
    pub(crate) available: bool,
    pub(crate) inspection: Option<&'a PredictionSourceInspection>,
}

impl crate::studio::Page for PredictionSaving<'_> {
    const FEATURE: FeatureId = FeatureId::Predict;
}

pub fn view<'a>(
    model: &'a ApplicationModel,
    settings: &'a SettingsModel,
    input: &PredictDraft<'_>,
) -> Element<'a, Action> {
    let draft = settings
        .draft
        .as_ref()
        .map(|state| &state.workflows.predict);
    let count = draft.and_then(|draft| matching_count(model, draft));
    let prediction = model.predict_snapshot.as_ref();
    let inspection = prediction.map(|snapshot| &snapshot.inspection);
    let path = draft.map_or("", |draft| draft.source.compiledpath.as_str());
    let matching = inspection.filter(|state| !path.is_empty() && state.path == path);
    let saving = PredictionSaving {
        draft,
        video: draft.is_some_and(|draft| draft.source.kind == SourceKind::VideoFile),
        counted: count.is_some(),
        limit: count.unwrap_or(u64::MAX),
        counting: matching.is_some_and(|state| state.active),
        available: input.editable
            && !path.is_empty()
            && !inspection.is_some_and(|state| state.active),
        inspection: matching.filter(|state| !state.active),
    };
    prediction_output::view(
        &prediction_output::State::default(),
        &saving,
        input,
        crate::view::workflow::output::content(
            FeatureId::Predict,
            model,
            settings,
            prediction.map(|snapshot| &snapshot.operation.output),
        ),
    )
}

#[cfg(test)]
mod tests {
    use super::matching_count;
    #[test]
    fn counts_only_bound_the_exact_settled_source() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut draft = model
            .settings_snapshot
            .as_ref()
            .unwrap()
            .settingsstate
            .workflows
            .predict
            .clone();
        draft.source.compiledpath = "selected.bin".into();
        {
            let inspected = &mut model.predict_snapshot.as_mut().unwrap().inspection;
            inspected.path = "selected.bin".into();
            inspected.count = 3;
        }
        assert_eq!(matching_count(&model, &draft), Some(3));
        draft.source.compiledpath = "replacement.bin".into();
        assert_eq!(matching_count(&model, &draft), None);
        draft.source.compiledpath = "selected.bin".into();
        model.predict_snapshot.as_mut().unwrap().inspection.active = true;
        assert_eq!(matching_count(&model, &draft), None);
        model.predict_snapshot.as_mut().unwrap().inspection.active = false;
        model.predict_snapshot.as_mut().unwrap().inspection.error = "unavailable".into();
        assert_eq!(matching_count(&model, &draft), None);
        model
            .predict_snapshot
            .as_mut()
            .unwrap()
            .inspection
            .error
            .clear();
        model.predict_snapshot.as_mut().unwrap().inspection.count = 0;
        assert_eq!(matching_count(&model, &draft), None);
    }
    #[test]
    fn total_settlement_edits_the_persisted_draft_once_and_never_restores_an_old_larger_value() {
        let mut model = crate::view_model::test_support::bootstrapped();
        let mut settings = crate::view::settings::SettingsModel::default();
        settings.install(model.settings_snapshot.as_ref().unwrap());
        settings
            .draft
            .as_mut()
            .unwrap()
            .workflows
            .predict
            .source
            .compiledpath = "small.bin".into();
        {
            let inspected = &mut model.predict_snapshot.as_mut().unwrap().inspection;
            inspected.path = "small.bin".into();
            inspected.count = 3;
        }
        let before = settings
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .predict
            .saving
            .clone();
        assert!(
            super::settle_total(&model, &mut settings)
                .unwrap()
                .is_some()
        );
        assert_eq!(
            settings
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .predict
                .saving
                .compiledtotal,
            3
        );
        assert!(
            super::settle_total(&model, &mut settings)
                .unwrap()
                .is_none()
        );
        let request = settings.take_request([true; 3]).unwrap();
        assert_eq!(request.updates.len(), 1);
        assert_eq!(
            request.updates[0],
            crate::generated::update_workflowspredictsavingcompiledtotal(3)
        );
        settings
            .draft
            .as_mut()
            .unwrap()
            .workflows
            .predict
            .source
            .compiledpath = "large.bin".into();
        assert!(
            super::settle_total(&model, &mut settings)
                .unwrap()
                .is_none()
        );
        {
            let inspected = &mut model.predict_snapshot.as_mut().unwrap().inspection;
            inspected.path = "large.bin".into();
            inspected.count = 20;
        }
        assert!(
            super::settle_total(&model, &mut settings)
                .unwrap()
                .is_none()
        );
        let saved = &settings.draft.as_ref().unwrap().workflows.predict.saving;
        assert_eq!(saved.compiledtotal, 3);
        assert_eq!(saved.singleenabled, before.singleenabled);
        assert_eq!(saved.videomode, before.videomode);
        assert_eq!(saved.videosamples, before.videosamples);
    }
}
