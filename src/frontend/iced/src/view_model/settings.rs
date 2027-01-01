use super::notices::{Origin, warning};
use super::*;
use crate::generated::{SettingsApplicationEvent, SettingsApplicationReply};

impl crate::generated::SettingsApplicationProjection<UiError> for ApplicationModel {
    /// Install a full settings projection subject to revision checks.
    fn project_settings_snapshot(&mut self, value: SettingsUiState) -> Result<(), UiError> {
        self.install_settings_snapshot(value).map(|_| ())
    }

    /// Dispatch preference updates and host setup events to their respective revision owners.
    fn project_settings_event(&mut self, event: SettingsApplicationEvent) -> Result<(), UiError> {
        let result = match event {
            SettingsApplicationEvent::SettingsChanged(value) => {
                self.install_settings_snapshot(value.snapshot)
            }
            SettingsApplicationEvent::SetupChanged(value) => self.install_system_info(value.info),
        };
        result?;
        Ok(())
    }

    /// Merge settings or setup replies using the same checks as event delivery.
    fn project_settings_reply(
        &mut self,
        _correlation: u64,
        reply: SettingsApplicationReply,
    ) -> Result<(), UiError> {
        let result = match reply {
            SettingsApplicationReply::Snapshot(_, snapshot) => {
                self.install_settings_snapshot(snapshot)
            }
            SettingsApplicationReply::Setup(info) => self.install_system_info(info),
        };
        result?;
        Ok(())
    }
}

/// Borrow selected device ordinals for Train, Validate, Predict, Export or Live, panicking on other
/// features.
pub(crate) fn selected_gpu_ordinals(
    feature: FeatureId,
    state: &crate::generated::GuiSettingsState,
) -> &[i32] {
    match feature {
        FeatureId::Train => &state.workflows.train.request.deviceids,
        FeatureId::Validate => std::slice::from_ref(&state.workflows.validate.request.deviceid),
        FeatureId::Predict => std::slice::from_ref(&state.workflows.predict.request.deviceid),
        FeatureId::Export => std::slice::from_ref(&state.workflows.exportstate.deviceid),
        FeatureId::Live => std::slice::from_ref(&state.workflows.live.request.deviceid),
        _ => unreachable!(),
    }
}

/// Iterate requested device ordinals absent from the current CUDA inventory.
pub(crate) fn missing_gpu_ordinals<'a>(
    selected: &'a [i32],
    inventory: &'a [crate::generated::CudaDeviceFact],
) -> impl Iterator<Item = i32> + 'a {
    selected
        .iter()
        .copied()
        .filter(|&ordinal| inventory.iter().all(|device| device.ordinal != ordinal))
}

/// Return the generated bounds for UI scale and four typography preferences in display order.
pub(crate) fn preference_ranges() -> [Option<(f32, f32)>; 5] {
    [
        crate::generated::constraint_uiuiscale(),
        crate::generated::constraint_uifontsize(),
        crate::generated::constraint_uisecondaryfontsize(),
        crate::generated::constraint_uimonofontsize(),
        crate::generated::constraint_uitextinputfontsize(),
    ]
    .map(settings_constraint_bounds)
}

/// Accept declared finite limits only when they form an increasing range after conversion.
pub(crate) fn settings_constraint_bounds(
    constraint: crate::generated::SettingsLeafConstraint,
) -> Option<(f32, f32)> {
    let (minimum, maximum) = constraint.minimum.zip(constraint.maximum)?;
    let range = (minimum as f32, maximum as f32);
    (constraint.finite && minimum.is_finite() && maximum.is_finite() && range.0 < range.1)
        .then_some(range)
}

impl ApplicationModel {
    /// Merge host details by revision and reject conflicting observations at equal revision.
    fn install_system_info(
        &mut self,
        info: crate::generated::SystemInfo,
    ) -> Result<super::reduction::Observation, UiError> {
        super::reduction::merge_observation(
            &mut self.system_info,
            info,
            |value| value.revision,
            "System Info",
        )
    }

    /// Update per-workflow GPU warnings and indicate missing preference constraints.
    pub(super) fn observe_settings_notices(&mut self) {
        let Some(state) = &self.settings_snapshot else {
            return;
        };
        for feature in [
            FeatureId::Train,
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
            FeatureId::Live,
        ] {
            let selected = super::selected_gpu_ordinals(feature, &state.settingsstate);
            let mut unavailable = missing_gpu_ordinals(selected, &state.cudadevices).peekable();
            let missing = unavailable.peek().is_some();
            self.notices.condition(Origin::Gpu(feature), missing, || {
                let missing: Vec<_> = unavailable.collect();
                warning(
                    "Selected GPU unavailable",
                    format!(
                        "{feature:?}: selected CUDA device ordinals {missing:?} are unavailable."
                    ),
                )
            });
        }
        let missing = preference_ranges().iter().any(Option::is_none);
        self.notices.condition(Origin::Settings, missing, || {
            warning(
                "Settings constraints unavailable",
                "Native range constraints are missing; affected controls are unavailable.",
            )
        });
    }
}
