use super::notices::{Origin, warning};
use super::*;

impl crate::generated::SettingsApplicationProjection<UiError> for ApplicationModel {
    fn project_settings_snapshot(&mut self, value: SettingsUiState) -> Result<(), UiError> {
        self.install_settings_snapshot(value).map(|_| ())
    }

    fn project_settings_event(&mut self, event: ApplicationEvent) {
        let result = match event {
            ApplicationEvent::SettingsSettingsChanged(value) => {
                self.install_settings_snapshot(value.snapshot)
            }
            ApplicationEvent::SettingsSetupChanged(value) => self.install_system_info(value.info),
            _ => unreachable!("generated Settings dispatch supplied another system event"),
        };
        if let Err(error) = result {
            self.report_error(crate::view_model::notices::Origin::Protocol, error);
        }
    }

    fn project_settings_reply(&mut self, _correlation: u64, reply: ApplicationReply) {
        let result = match reply {
            ApplicationReply::SettingsUpdate(snapshot)
            | ApplicationReply::SettingsLiveProfile(snapshot)
            | ApplicationReply::SettingsReset(snapshot) => self.install_settings_snapshot(snapshot),
            ApplicationReply::SettingsSetup(info) => self.install_system_info(info),
            _ => unreachable!("generated Settings dispatch supplied another system reply"),
        };
        if let Err(error) = result {
            self.report_error(crate::view_model::notices::Origin::Protocol, error);
        }
    }
}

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

pub(crate) fn settings_constraint_bounds(
    constraint: crate::generated::SettingsLeafConstraint,
) -> Option<(f32, f32)> {
    let (minimum, maximum) = constraint.minimum.zip(constraint.maximum)?;
    let range = (minimum as f32, maximum as f32);
    (constraint.finite && minimum.is_finite() && maximum.is_finite() && range.0 < range.1)
        .then_some(range)
}

impl ApplicationModel {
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
            let unavailable = |ordinal: &&i32| {
                state
                    .cudadevices
                    .iter()
                    .all(|device| device.ordinal != **ordinal)
            };
            self.notices.condition(Origin::Gpu(feature), selected.iter().any(|ordinal| unavailable(&ordinal)), || {
                let missing: Vec<_> = selected.iter().filter(unavailable).collect();
                warning("Selected GPU unavailable", format!("{feature:?}: selected CUDA device ordinals {missing:?} are unavailable."))
            });
        }
        let missing = [
            crate::generated::constraint_uiuiscale(),
            crate::generated::constraint_uifontsize(),
            crate::generated::constraint_uisecondaryfontsize(),
            crate::generated::constraint_uimonofontsize(),
            crate::generated::constraint_uitextinputfontsize(),
        ]
        .into_iter()
        .any(|constraint| super::settings_constraint_bounds(constraint).is_none());
        self.notices.condition(Origin::Settings, missing, || {
            warning(
                "Settings constraints unavailable",
                "Native range constraints are missing; affected controls are unavailable.",
            )
        });
    }
}
