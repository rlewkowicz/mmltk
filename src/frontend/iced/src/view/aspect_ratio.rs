use crate::fluent_theme::Element;
use crate::generated::WorkspaceAspectRatio;

pub(crate) struct AspectChoices {
    selected: WorkspaceAspectRatio,
    pub(crate) enabled: bool,
}

impl crate::studio::Page for AspectChoices {
    const FEATURE: crate::generated::FeatureId = crate::generated::FeatureId::Train;
}

pub(crate) struct AspectChoice {
    pub(crate) kind: WorkspaceAspectRatio,
    pub(crate) id: &'static str,
    pub(crate) label: &'static str,
    pub(crate) active: bool,
}

impl AspectChoices {
    pub(crate) fn iter(&self) -> impl Iterator<Item = AspectChoice> {
        crate::generated::WORKSPACE_ASPECT_RATIO_VALUES
            .iter()
            .copied()
            .map(|kind| AspectChoice {
                kind,
                id: option_id(kind),
                label: label(kind),
                active: self.selected == kind,
            })
    }
}

pub const fn option_id(aspect: crate::generated::WorkspaceAspectRatio) -> &'static str {
    match aspect {
        crate::generated::WorkspaceAspectRatio::Widescreen => "workflow.aspect.widescreen",
        crate::generated::WorkspaceAspectRatio::Portrait => "workflow.aspect.portrait",
        crate::generated::WorkspaceAspectRatio::Standard => "workflow.aspect.standard",
        crate::generated::WorkspaceAspectRatio::Photo => "workflow.aspect.photo",
        crate::generated::WorkspaceAspectRatio::Square => "workflow.aspect.square",
        crate::generated::WorkspaceAspectRatio::SixteenTen => "workflow.aspect.sixteen_ten",
    }
}

pub fn label(aspect: crate::generated::WorkspaceAspectRatio) -> &'static str {
    match aspect {
        crate::generated::WorkspaceAspectRatio::Widescreen => "16:9",
        crate::generated::WorkspaceAspectRatio::Portrait => "9:16",
        crate::generated::WorkspaceAspectRatio::Standard => "4:3",
        crate::generated::WorkspaceAspectRatio::Photo => "3:2",
        crate::generated::WorkspaceAspectRatio::Square => "1:1",
        crate::generated::WorkspaceAspectRatio::SixteenTen => "16:10",
    }
}

pub fn height_factor(aspect: crate::generated::WorkspaceAspectRatio) -> f32 {
    match aspect {
        crate::generated::WorkspaceAspectRatio::Widescreen => 9.0 / 16.0,
        crate::generated::WorkspaceAspectRatio::Portrait => 16.0 / 9.0,
        crate::generated::WorkspaceAspectRatio::Standard => 3.0 / 4.0,
        crate::generated::WorkspaceAspectRatio::Photo => 2.0 / 3.0,
        crate::generated::WorkspaceAspectRatio::Square => 1.0,
        crate::generated::WorkspaceAspectRatio::SixteenTen => 10.0 / 16.0,
    }
}

#[cfg(test)]
pub fn extent_for_width(width: f32, aspect: crate::generated::WorkspaceAspectRatio) -> (f32, f32) {
    let width = width.max(1.0);
    (width, width * height_factor(aspect))
}

/// Fit an aspect-preserving workspace inside the actual page-body budget.
pub fn fit_extent(
    width: f32,
    height: f32,
    aspect: crate::generated::WorkspaceAspectRatio,
) -> (f32, f32) {
    let factor = height_factor(aspect);
    let height = (width.max(1.0) * factor).min(height.max(1.0));
    (height / factor, height)
}

pub fn selector<'a, Message: Clone + 'a>(
    selected: crate::generated::WorkspaceAspectRatio,
    enabled: bool,
    message: fn(crate::generated::WorkspaceAspectRatio) -> Message,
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

    #[test]
    fn every_ratio_fits_small_and_wide_body_budgets() {
        for aspect in crate::generated::WORKSPACE_ASPECT_RATIO_VALUES {
            for (width, height) in [(600.0, 220.0), (900.0, 600.0), (400.0, 1.0)] {
                let (w, h) = fit_extent(width, height, *aspect);
                assert!(w <= width + 0.001 && h <= height + 0.001);
                assert!((h / w - height_factor(*aspect)).abs() < 0.001);
            }
        }
    }

    #[test]
    fn every_generated_ratio_has_exact_width_geometry() {
        let expected = [
            (
                crate::generated::WorkspaceAspectRatio::Widescreen,
                9.0 / 16.0,
            ),
            (crate::generated::WorkspaceAspectRatio::Portrait, 16.0 / 9.0),
            (crate::generated::WorkspaceAspectRatio::Standard, 3.0 / 4.0),
            (crate::generated::WorkspaceAspectRatio::Photo, 2.0 / 3.0),
            (crate::generated::WorkspaceAspectRatio::Square, 1.0),
            (
                crate::generated::WorkspaceAspectRatio::SixteenTen,
                10.0 / 16.0,
            ),
        ];
        assert_eq!(
            crate::generated::WORKSPACE_ASPECT_RATIO_VALUES.len(),
            expected.len()
        );
        for (aspect, factor) in expected {
            assert_eq!(
                crate::generated::WORKSPACE_ASPECT_RATIO_VALUES
                    .iter()
                    .filter(|candidate| **candidate == aspect)
                    .count(),
                1
            );
            assert!((height_factor(aspect) - factor).abs() < f32::EPSILON);
            assert!(!label(aspect).is_empty());
            assert_eq!(extent_for_width(800.0, aspect), (800.0, 800.0 * factor));
        }
    }
}
