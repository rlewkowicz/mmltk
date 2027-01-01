use crate::fluent_theme::Element;
use crate::generated::{self, WorkspaceAspectRatio};

/// Use the draft workspace ratio or the generated native default.
pub(crate) fn selected(draft: Option<&generated::GuiSettingsState>) -> WorkspaceAspectRatio {
    draft.map_or_else(
        || generated::default_uiworkspaceaspectratio().expect("native workspace aspect ratio"),
        |draft| draft.ui.workspaceaspectratio,
    )
}

/// Display metadata and scaling for one workspace shape.
pub(crate) struct Presentation {
    /// Stable control identity for this aspect option.
    pub(crate) id: &'static str,
    /// Displayed width-to-height ratio.
    pub(crate) label: &'static str,
    /// Multiplier converting available width to corresponding height.
    pub(crate) height_factor: f32,
}

/// Map a native ratio to its selector identity and dimensions.
pub(crate) const fn presentation(aspect: WorkspaceAspectRatio) -> Presentation {
    use WorkspaceAspectRatio::*;
    let (id, label, height_factor) = match aspect {
        Widescreen => ("workflow.aspect.widescreen", "16:9", 9.0 / 16.0),
        Portrait => ("workflow.aspect.portrait", "9:16", 16.0 / 9.0),
        Standard => ("workflow.aspect.standard", "4:3", 3.0 / 4.0),
        Photo => ("workflow.aspect.photo", "3:2", 2.0 / 3.0),
        Square => ("workflow.aspect.square", "1:1", 1.0),
        SixteenTen => ("workflow.aspect.sixteen_ten", "16:10", 10.0 / 16.0),
    };
    Presentation {
        id,
        label,
        height_factor,
    }
}

/// Aspect selector state shared by workspace layouts.
pub(crate) struct AspectChoices {
    /// Ratio currently highlighted by the selector.
    selected: WorkspaceAspectRatio,
    /// Permit the user to choose another ratio.
    pub(crate) enabled: bool,
}

impl crate::studio::Page for AspectChoices {
    /// Associate the aspect selector with the training template.
    const FEATURE: generated::FeatureId = generated::FeatureId::Train;
}

/// Selectable ratio projected for one control.
pub(crate) struct AspectChoice {
    /// Native ratio returned when this option is chosen.
    pub(crate) kind: WorkspaceAspectRatio,
    /// Widget identity used to locate this ratio.
    pub(crate) id: &'static str,
    /// Compact ratio text displayed on the option.
    pub(crate) label: &'static str,
    /// The option matches the current workspace ratio.
    pub(crate) active: bool,
}

impl AspectChoices {
    /// Yield all generated ratios with the active choice marked.
    pub(crate) fn iter(&self) -> impl Iterator<Item = AspectChoice> {
        generated::WORKSPACE_ASPECT_RATIO_VALUES
            .iter()
            .map(|&kind| {
                let aspect = presentation(kind);
                AspectChoice {
                    kind,
                    id: aspect.id,
                    label: aspect.label,
                    active: self.selected == kind,
                }
            })
    }
}

/// Clamp logical width to at least one before deriving height.
pub fn extent_for_width(width: f32, aspect: WorkspaceAspectRatio) -> (f32, f32) {
    let width = width.max(1.0);
    (width, width * presentation(aspect).height_factor)
}

/// Render the selector and translate choices through the supplied message constructor.
pub fn selector<'a, Message: Clone + 'a>(
    selected: WorkspaceAspectRatio,
    enabled: bool,
    message: fn(WorkspaceAspectRatio) -> Message,
) -> Element<'a, Message> {
    use crate::studio::aspect_options as site;
    site::view(
        &site::State::default(),
        &AspectChoices { selected, enabled },
    )
    .map(move |action| match action {
        site::Action::ChoicesSelect(aspect) => message(aspect),
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use WorkspaceAspectRatio::*;

    const EXPECTED: [(WorkspaceAspectRatio, &str, u8, u8); 6] = [
        (Widescreen, "workflow.aspect.widescreen", 16, 9),
        (Portrait, "workflow.aspect.portrait", 9, 16),
        (Standard, "workflow.aspect.standard", 4, 3),
        (Photo, "workflow.aspect.photo", 3, 2),
        (Square, "workflow.aspect.square", 1, 1),
        (SixteenTen, "workflow.aspect.sixteen_ten", 16, 10),
    ];

    #[test]
    fn selection_uses_the_native_default_until_a_draft_is_installed() {
        let model = crate::view_model::test_support::bootstrapped();
        let mut draft = model.settings_snapshot.unwrap().settingsstate;
        assert_eq!(selected(None), draft.ui.workspaceaspectratio);
        for &aspect in generated::WORKSPACE_ASPECT_RATIO_VALUES {
            draft.ui.workspaceaspectratio = aspect;
            assert_eq!(selected(Some(&draft)), aspect);
        }
    }

    #[test]
    fn every_ratio_fills_the_available_width_even_on_short_pages() {
        for (aspect, _, x, y) in EXPECTED {
            let factor = f32::from(y) / f32::from(x);
            for width in [0.0, 400.0, 900.0, 1739.0] {
                let (w, h) = extent_for_width(width, aspect);
                assert_eq!(w, width.max(1.0));
                assert!((h / w - factor).abs() < 0.001);
            }
        }
    }

    #[test]
    fn every_generated_ratio_has_exact_width_geometry() {
        assert_eq!(
            generated::WORKSPACE_ASPECT_RATIO_VALUES.len(),
            EXPECTED.len()
        );
        for (aspect, _, x, y) in EXPECTED {
            let factor = f32::from(y) / f32::from(x);
            assert_eq!(presentation(aspect).height_factor, factor);
            assert_eq!(extent_for_width(800.0, aspect), (800.0, 800.0 * factor));
        }
    }

    #[test]
    fn choices_preserve_native_order_and_select_only_the_requested_ratio() {
        for &selected in generated::WORKSPACE_ASPECT_RATIO_VALUES {
            let choices = AspectChoices {
                selected,
                enabled: true,
            };
            let mut items = choices.iter();
            for (kind, id, x, y) in EXPECTED {
                let item = items.next().unwrap();
                assert_eq!(item.kind, kind);
                assert_eq!(item.id, id);
                assert_eq!(item.label, format!("{x}:{y}"));
                assert_eq!(item.active, kind == selected);
            }
            assert!(items.next().is_none());
        }
    }
}
