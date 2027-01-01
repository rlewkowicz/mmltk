use crate::fluent_theme::Element;
use crate::generated::FeatureId;
use crate::studio::layout::{Number, number};
use crate::studio::{app, navigation};
use crate::view_model::Typography;

/// Provides the workspace switcher with ordered routes and scaled typography.
pub(crate) struct Navigation {
    /// Feature highlighted as the current workspace.
    pub(crate) active: FeatureId,
    /// Application routes borrowed in their configured display order.
    pub(crate) routes: &'static [app::Route],
    /// Tab font size scaled by the primary typography preference.
    pub(crate) primary: f32,
    /// Brand size scaled with primary text.
    pub(crate) brand: f32,
    /// Logical width available to the route controls.
    pub(crate) available: f32,
}

impl crate::studio::Global for Navigation {}

/// Return feature identities in application navigation order.
pub(crate) fn order() -> [FeatureId; crate::generated::FEATURE_ID_VALUES.len()] {
    app::ROUTES.each_ref().map(|tab| tab.feature)
}

/// Build the responsive route selector and emit the chosen feature.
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

/// Look up the route's human-readable workspace title.
pub const fn label(feature: FeatureId) -> &'static str {
    app::route(feature).label
}

/// Return the persistent navigation control identity assigned by the route.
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
