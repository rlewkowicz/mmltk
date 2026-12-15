use crate::fluent_theme::Element;
use crate::generated::{FeatureId, SourceTransfer, SOURCE_TRANSFER_VALUES, data_loading_binding as binding};
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use iced::widget::{column, container, space, text};

#[derive(Debug, Clone, Copy)]
pub enum Message {
    Transfer(SourceTransfer),
    NumaNode(i32),
}

pub(crate) fn transfer_label(transfer: SourceTransfer) -> &'static str {
    match transfer {
        SourceTransfer::Auto => "Automatic",
        SourceTransfer::DmaRequired => "Require DMA",
        SourceTransfer::H2d => "Host to device",
        SourceTransfer::GdrCopy => "GDRCopy",
    }
}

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
        Message::Transfer(value) => settings.edit(EditCadence::Immediate, |draft| {
            (fields.sourcetransfer.edit)(draft, value)
        }),
        Message::NumaNode(value) => settings.edit(EditCadence::Debounced, |draft| {
            (fields.numanode.edit)(draft, value)
        }),
    }
}

pub fn view<'a>(
    feature: FeatureId,
    settings: &SettingsModel,
    enabled: bool,
) -> Element<'a, Message> {
    if feature != FeatureId::Explore {
        return space::vertical().height(0).into();
    }
    let Some(fields) = settings
        .draft
        .as_ref()
        .and_then(|state| binding(feature, state))
    else {
        return space::vertical().height(0).into();
    };
    let selection = fields.sourcetransfer;
    let mut choices = crate::view::shared::controls::grid(116.0, 2);
    for &transfer in SOURCE_TRANSFER_VALUES {
        let label = transfer_label(transfer);
        choices = choices.push(crate::view::shared::controls::selected_cell(
            format!("{}.{transfer:?}", selection.constraint.stable_field_id),
            label,
            selection.value == transfer,
            enabled.then_some(Message::Transfer(transfer)),
        ));
    }
    column![
        crate::view::shared::card_header(text("Data loading & execution").size(18)),
        container(choices).id(selection.constraint.stable_field_id.to_string()),
        super::fields::number_i32(
            "NUMA node",
            fields.numanode.value,
            fields.numanode.constraint,
            enabled,
            Message::NumaNode
        ),
    ]
    .spacing(super::FIELD_SPACING)
    .into()
}

#[cfg(test)]
mod tests {
    use super::*;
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
                update(feature, &mut settings, Message::Transfer(SourceTransfer::GdrCopy)).unwrap(),
                EditSchedule::FlushNow
            ));
            assert!(matches!(
                update(feature, &mut settings, Message::NumaNode(3)).unwrap(),
                EditSchedule::Debounce(_)
            ));
            let after = binding(feature, settings.draft.as_ref().unwrap()).unwrap();
            assert_eq!(after.sourcetransfer.value, SourceTransfer::GdrCopy);
            assert_eq!(after.numanode.value, 3);
            assert_eq!(
                after.numanode.constraint.stable_field_id,
                before.numanode.constraint.stable_field_id
            );
        }
        let mut settings = crate::view::settings::installed_settings_model();
        let before = binding(FeatureId::Predict, settings.draft.as_ref().unwrap()).unwrap();
        assert!(binding(FeatureId::Live, settings.draft.as_ref().unwrap()).is_none());
        assert!(update(FeatureId::Live, &mut settings, Message::Transfer(SourceTransfer::GdrCopy)).is_err());
        assert!(update(FeatureId::Live, &mut settings, Message::NumaNode(3)).is_err());
        let after = binding(FeatureId::Predict, settings.draft.as_ref().unwrap()).unwrap();
        assert_eq!(after.sourcetransfer.value, before.sourcetransfer.value);
        assert_eq!(after.numanode.value, before.numanode.value);
    }
}
