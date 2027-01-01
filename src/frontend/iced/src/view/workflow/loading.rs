use crate::fluent_theme::Element;
use crate::generated::{FeatureId, data_loading_binding as binding, settings_access::ExploreDraft};
use crate::studio::loading;
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view::shared::source_transfer::TransferOptions;
use iced::widget::space;
/// Shares the loading template's transfer and NUMA interactions.
pub(crate) use loading::Action as Message;

/// Reject transfer edits from other workflows, applying valid transfer choices immediately and
/// debouncing NUMA changes.
pub fn update(
    feature: FeatureId,
    settings: &mut SettingsModel,
    message: Message,
) -> Result<EditSchedule, String> {
    let fields = settings
        .draft
        .as_ref()
        .and_then(|state| binding(feature, state))
        .ok_or_else(|| "Workflow execution settings are unavailable".to_owned())?;
    match message {
        Message::TransferChoose(origin, value) => {
            if origin != feature {
                return Err("The transfer selection belongs to a different workflow.".into());
            }
            settings.edit(EditCadence::Immediate, |draft| {
                (fields.sourcetransfer.edit)(draft, value)
            })
        }
        Message::SettingsNumaNode(value) => settings.edit(EditCadence::Debounced, |draft| {
            (fields.numanode.edit)(draft, value)
        }),
    }
}

/// Render loading controls only for Explore with available draft bindings.
pub fn view<'a>(
    feature: FeatureId,
    settings: &SettingsModel,
    enabled: bool,
) -> Element<'a, Message> {
    if feature != FeatureId::Explore {
        return space::vertical().height(0).into();
    }
    let Some(state) = settings.draft.as_ref() else {
        return space::vertical().height(0).into();
    };
    let Some(fields) = binding(feature, state) else {
        return space::vertical().height(0).into();
    };
    let transfer = TransferOptions::new(feature, &fields.sourcetransfer, enabled, false);
    let draft = ExploreDraft::new(state, enabled, settings.scope());
    loading::view(&loading::State::default(), &transfer, &draft)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::SourceTransfer;
    #[test]
    fn generated_execution_controls_preserve_local_drafts_and_edit_cadence() {
        for feature in [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Explore,
        ] {
            let mut settings = crate::view::settings::installed_settings_model();
            let before = binding(feature, settings.draft.as_ref().unwrap()).unwrap();
            assert_eq!(before.sourcetransfer.value, SourceTransfer::Auto);
            assert_eq!(
                before.numanode.value,
                crate::generated::default_workflowsexplorenumanode().unwrap()
            );
            assert!(matches!(
                update(
                    feature,
                    &mut settings,
                    Message::TransferChoose(feature, SourceTransfer::GdrCopy)
                )
                .unwrap(),
                EditSchedule::FlushNow
            ));
            assert!(matches!(
                update(feature, &mut settings, Message::SettingsNumaNode(3)).unwrap(),
                EditSchedule::Debounce(_)
            ));
            let after = binding(feature, settings.draft.as_ref().unwrap()).unwrap();
            assert_eq!(after.sourcetransfer.value, SourceTransfer::GdrCopy);
            assert_eq!(
                after.sourcetransfer.constraint.stable_field_id,
                before.sourcetransfer.constraint.stable_field_id
            );
            assert_eq!(after.numanode.value, 3);
            assert_eq!(
                after.numanode.constraint.stable_field_id,
                before.numanode.constraint.stable_field_id
            );
        }
        let mut settings = crate::view::settings::installed_settings_model();
        let before = binding(FeatureId::Predict, settings.draft.as_ref().unwrap()).unwrap();
        assert!(binding(FeatureId::Live, settings.draft.as_ref().unwrap()).is_none());
        assert!(
            update(
                FeatureId::Live,
                &mut settings,
                Message::TransferChoose(FeatureId::Live, SourceTransfer::GdrCopy)
            )
            .is_err()
        );
        assert!(update(FeatureId::Live, &mut settings, Message::SettingsNumaNode(3)).is_err());
        let after = binding(FeatureId::Predict, settings.draft.as_ref().unwrap()).unwrap();
        assert_eq!(after.sourcetransfer.value, before.sourcetransfer.value);
        assert_eq!(after.numanode.value, before.numanode.value);
    }
}
