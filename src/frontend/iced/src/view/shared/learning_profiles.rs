use crate::generated::{FeatureId, LearningProfileDefinition};
use crate::studio::Weights;
use crate::view_model::ApplicationModel;

/// Find the first installed learning profile matching both pixel dimensions of a square crop.
pub(crate) fn for_crop(
    model: &ApplicationModel,
    width: u32,
    height: u32,
) -> Option<&LearningProfileDefinition> {
    model
        .settings_snapshot
        .as_ref()?
        .learningprofiles
        .profiles
        .iter()
        .find(|profile| profile.cropsize == width && width == height)
}

/// Collects owned profile details for display outside the catalog.
pub(crate) struct ProfileDetails {
    /// Profile identifier used for selection and output naming.
    pub(crate) key: String,
    /// Human-readable catalog caption.
    pub(crate) name: String,
    /// Side length of the square learning crop in pixels.
    pub(crate) cropsize: u32,
    /// Preset display name or its configured name when unresolved.
    pub(crate) preset: String,
    /// Model input resolution in pixels when the preset resolves.
    pub(crate) resolution: Option<u32>,
    /// Class names joined in catalog order for display.
    pub(crate) classes: String,
}

impl From<&LearningProfileDefinition> for ProfileDetails {
    /// Copy profile details, resolving preset captions and resolution where possible.
    fn from(profile: &LearningProfileDefinition) -> Self {
        let preset = Weights::preset_entry(&profile.presetname);
        Self {
            key: profile.key.clone(),
            name: profile.label.clone(),
            cropsize: profile.cropsize,
            preset: preset.map_or_else(
                || profile.presetname.clone(),
                |entry| entry.displayname.to_string(),
            ),
            resolution: preset.map(|entry| entry.resolution),
            classes: profile.classes.join(", "),
        }
    }
}

/// Provides workflow-specific learning profile choices and catalog warnings.
pub(crate) struct LearningProfiles<'a> {
    /// Feature whose draft accepts a profile choice.
    pub(crate) workflow: FeatureId,
    /// Current profile key or an empty string without a selection.
    pub(crate) selected: &'a str,
    /// Whether the selection field exists and workflow and native settings permit a settled edit.
    pub(crate) editable: bool,
    /// Resolved information for a matching selected profile.
    pub(crate) details: Option<ProfileDetails>,
    /// Catalog warning text or an empty string before installation.
    pub(crate) warning: &'a str,
    /// Borrowed definitions from the installed learning profile catalog.
    profiles: &'a [LearningProfileDefinition],
}

/// Supplies one entry in the learning profile selector.
pub(crate) struct Choice<'a> {
    /// Value to store, empty for the option clearing the profile.
    pub(crate) id: &'a str,
    /// Control identity using a dedicated token for the empty choice.
    pub(crate) token: &'a str,
    /// User-facing name of the profile choice.
    pub(crate) label: &'a str,
}

impl<'a> LearningProfiles<'a> {
    /// Offer learning profile selection in Train and Annotate.
    pub(crate) const fn supports(feature: FeatureId) -> bool {
        matches!(feature, FeatureId::Train | FeatureId::Annotate)
    }

    /// Resolve the current profile and disable edits until workflow and native settings settle.
    pub(crate) fn new(
        model: &'a ApplicationModel,
        workflow: FeatureId,
        selected: Option<&'a str>,
        settled: bool,
    ) -> Self {
        let catalog = model
            .settings_snapshot
            .as_ref()
            .map(|s| &s.learningprofiles);
        let profiles = catalog.map_or(&[][..], |c| c.profiles.as_slice());
        Self {
            workflow,
            selected: selected.unwrap_or_default(),
            editable: selected.is_some()
                && settled
                && model.workflow_settings_edit_available(workflow)
                && !model.native_settings_unsettled(),
            details: profiles
                .iter()
                .find(|profile| Some(profile.key.as_str()) == selected)
                .map(ProfileDetails::from),
            warning: catalog.map_or("", |c| c.warning.as_str()),
            profiles,
        }
    }

    /// Yield the clear option followed by installed profiles in catalog order.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Choice<'_>> {
        std::iter::once(Choice {
            id: "",
            token: "none",
            label: "None",
        })
        .chain(self.profiles.iter().map(|profile| Choice {
            id: &profile.key,
            token: &profile.key,
            label: &profile.label,
        }))
    }
}
