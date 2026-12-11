use crate::fluent_theme::Element;
use crate::generated::{
    self as native, AugmentationGroupConfig, GpuAugmentationConfig, GuiSettingsState,
    SettingsLeafConstraint, SettingsValueUpdate,
};
use crate::view::shared::{CardHeading, card_section, controls};
use crate::view::workflow::fields;
use iced::widget::{column, text};

pub type ScalarEdit = fn(&mut GuiSettingsState, f32) -> SettingsValueUpdate;
type ScalarField = (SettingsLeafConstraint, ScalarEdit);

fn scalar<'a>(
    label: &'static str,
    value: f32,
    (constraint, edit): ScalarField,
    enabled: bool,
) -> Element<'a, super::Message> {
    fields::decimal_f32(label, value, constraint, enabled, move |value| {
        super::Message::AugmentationScalar(edit, value)
    })
}

fn group<'a>(
    title: &'static str,
    config: &AugmentationGroupConfig,
    [probability, mut minimum, mut maximum]: [ScalarField; 3],
    enabled: bool,
) -> Element<'a, super::Message> {
    minimum.0.maximum = Some(f64::from(config.maxstrength));
    maximum.0.minimum = Some(f64::from(config.minstrength));
    card_section(
        title,
        CardHeading::H3,
        controls::grid(84.0, 3)
            .push(scalar(
                "Probability",
                config.probability,
                probability,
                enabled,
            ))
            .push(scalar(
                "Minimum strength",
                config.minstrength,
                minimum,
                enabled,
            ))
            .push(scalar(
                "Maximum strength",
                config.maxstrength,
                maximum,
                enabled,
            )),
    )
}

pub fn view<'a>(config: &GpuAugmentationConfig, enabled: bool) -> Element<'a, super::Message> {
    column![
        text("Probability: 0 disables an effect; 1 always applies it. Strengths range from 0 to 1. Turning GPU augmentation off retains these settings.").size(12),
        crate::view::shared::separator::paired_groups(286.0, [group(
            "Geometry",
            &config.geometry,
            [
                (
                    native::constraint_workflowstrainrequestgpuaugmentationgeometryprobability(),
                    native::edit_workflowstrainrequestgpuaugmentationgeometryprobability,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationgeometryminstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationgeometryminstrength,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationgeometrymaxstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationgeometrymaxstrength,
                ),
            ],
            enabled,
        ), group(
            "Resize",
            &config.resize,
            [
                (
                    native::constraint_workflowstrainrequestgpuaugmentationresizeprobability(),
                    native::edit_workflowstrainrequestgpuaugmentationresizeprobability,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationresizeminstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationresizeminstrength,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationresizemaxstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationresizemaxstrength,
                ),
            ],
            enabled,
        ), group(
            "Color",
            &config.color,
            [
                (
                    native::constraint_workflowstrainrequestgpuaugmentationcolorprobability(),
                    native::edit_workflowstrainrequestgpuaugmentationcolorprobability,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationcolorminstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationcolorminstrength,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationcolormaxstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationcolormaxstrength,
                ),
            ],
            enabled,
        ), group(
            "Noise",
            &config.noise,
            [
                (
                    native::constraint_workflowstrainrequestgpuaugmentationnoiseprobability(),
                    native::edit_workflowstrainrequestgpuaugmentationnoiseprobability,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationnoiseminstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationnoiseminstrength,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationnoisemaxstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationnoisemaxstrength,
                ),
            ],
            enabled,
        ), group(
            "Blur",
            &config.blur,
            [
                (
                    native::constraint_workflowstrainrequestgpuaugmentationblurprobability(),
                    native::edit_workflowstrainrequestgpuaugmentationblurprobability,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationblurminstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationblurminstrength,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationblurmaxstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationblurmaxstrength,
                ),
            ],
            enabled,
        ), group(
            "Occlusion",
            &config.occlusion,
            [
                (
                    native::constraint_workflowstrainrequestgpuaugmentationocclusionprobability(),
                    native::edit_workflowstrainrequestgpuaugmentationocclusionprobability,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationocclusionminstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationocclusionminstrength,
                ),
                (
                    native::constraint_workflowstrainrequestgpuaugmentationocclusionmaxstrength(),
                    native::edit_workflowstrainrequestgpuaugmentationocclusionmaxstrength,
                ),
            ],
            enabled,
        ), card_section(
            "Copy-paste",
            CardHeading::H3,
            fields::numeric_grid().push(scalar(
                "Probability",
                config.copypasteprobability,
                (
                    native::constraint_workflowstrainrequestgpuaugmentationcopypasteprobability(),
                    native::edit_workflowstrainrequestgpuaugmentationcopypasteprobability,
                ),
                enabled,
            )),
        )]),
    ]
    .spacing(2.0 * crate::view::workflow::FIELD_SPACING)
    .into()
}
