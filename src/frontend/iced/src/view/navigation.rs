use crate::fluent_theme::Element;
use crate::generated::FeatureId;
use crate::studio::layout::{Number, number};
use crate::studio::{app, navigation};
use crate::view_model::Typography;

pub(crate) struct Navigation {
    pub(crate) active: FeatureId,
    pub(crate) routes: &'static [app::Route],
    pub(crate) primary: f32,
    pub(crate) brand: f32,
    pub(crate) available: f32,
}

impl crate::studio::Global for Navigation {}

pub(crate) fn order() -> [FeatureId; crate::generated::FEATURE_ID_VALUES.len()] {
    app::ROUTES.each_ref().map(|tab| tab.feature)
}

pub fn view(
    active: FeatureId,
    typography: Typography,
    available: f32,
) -> Element<'static, FeatureId> {
    let tabs = Navigation {
        active,
        routes: &app::ROUTES,
        available,
        primary: number(Number::RouteFont) * typography.primary / 14.0,
        brand: number(Number::BrandSize) * typography.primary / 14.0,
    };
    navigation::view(&navigation::State::default(), &tabs).map(|action| match action {
        navigation::Action::TabsSelect(feature) => feature,
    })
}

pub const fn label(feature: FeatureId) -> &'static str {
    app::route(feature).label
}

pub const fn stable_id(feature: FeatureId) -> &'static str {
    app::route(feature).id
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn visual_inventory_is_an_exhaustive_generated_feature_permutation() {
        assert_eq!(
            order().map(label),
            [
                "Train", "Validate", "Predict", "Export", "Live", "Annotate", "Explore"
            ]
        );
        assert_eq!(order().len(), crate::generated::FEATURE_ID_VALUES.len());
        for feature in crate::generated::FEATURE_ID_VALUES {
            assert_eq!(
                order()
                    .iter()
                    .filter(|candidate| *candidate == feature)
                    .count(),
                1
            );
            assert!(!label(*feature).is_empty());
            assert!(stable_id(*feature).starts_with("navigation."));
        }
    }
}
