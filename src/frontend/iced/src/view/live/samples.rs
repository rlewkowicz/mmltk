use super::{Message, Outcome};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::settings::{EditCadence, SettingsModel};
use crate::view::shared::Choices;
use crate::view::shared::learning_profiles::{self, ProfileDetails};
use crate::view_model::{ApplicationModel, LiveDraw};

/// Describes a change to Live sample output settings.
#[derive(Debug, Clone)]
pub enum Edit {
    /// Select the full image or a numbered learning crop.
    Crop(
        /// Original one-based crop number, with zero selecting the full image.
        u32,
    ),
    /// Choose how to determine saved image dimensions.
    Size(
        /// Save size policy applied to the captured image.
        LiveSaveSize,
    ),
    /// Choose how image content fits the output dimensions.
    Resize(
        /// Dataset, letterbox or stretch preference for resizing.
        LiveResizePreference,
    ),
    /// Set a custom horizontal extent for saved images.
    Width(
        /// Proposed width in pixels subject to the settings constraint.
        u32,
    ),
    /// Set a custom vertical extent for saved images.
    Height(
        /// Proposed height in pixels subject to the settings constraint.
        u32,
    ),
    /// Clear the compiled bin override to use the selected dataset.
    ResetBin,
}

/// Apply validated sample edits, debouncing dimensions and returning settings errors to the caller.
pub(super) fn edit(settings: &mut SettingsModel, edit: Edit) -> Result<Outcome, String> {
    let cadence = match edit {
        Edit::Width(_) | Edit::Height(_) => EditCadence::Debounced,
        _ => EditCadence::Immediate,
    };
    settings
        .edit(cadence, |draft| match edit {
            Edit::Crop(number) => edit_workflowslivesampleslearningcrop(draft, number),
            Edit::Size(v) => edit_workflowslivesamplessize(draft, v),
            Edit::Resize(v) => edit_workflowslivesamplesresize(draft, v),
            Edit::Width(v) => edit_workflowslivesamplescustomwidth(draft, v),
            Edit::Height(v) => edit_workflowslivesamplescustomheight(draft, v),
            Edit::ResetBin => edit_workflowslivesamplesbinoverride(draft, String::new()),
        })
        .map(Outcome::SettingsEdited)
}

/// Summarizes which hold, save and refinement actions are available for the displayed frame.
pub(crate) struct LiveRetention<'a> {
    /// Borrowed capture state used to explain retention availability.
    pub(crate) state: Option<&'a LiveSnapshot>,
    /// Whether Live edits can currently be dispatched.
    pub(crate) available: bool,
    /// Whether the installed sample settings specify a destination.
    pub(crate) destination: bool,
    /// Whether annotation is idle and has no pending refinement.
    pub(crate) review: bool,
    /// Whether the displayed image is a held frame.
    pub(crate) held: bool,
    /// Whether the held frame has a settled crop, destination, usable catalog and ready save
    /// geometry in an eligible collection phase.
    pub(crate) keep: bool,
    /// Installed learning crop number, with zero denoting full frame.
    pub(crate) crop: u32,
    /// Held catalog's save failure text or an empty string.
    pub(crate) catalog_error: &'a str,
}

/// Bind hold and keep to the displayed frame and refinement to the current annotation epoch.
pub(super) fn retention<'a>(
    model: &'a ApplicationModel,
    draft: Option<&LiveViewState>,
    draw: Option<&LiveDraw<'_>>,
) -> Element<'a, Message> {
    use crate::studio::live_retention;
    let state = model.live_snapshot.as_ref();
    let drawn = draw.and_then(LiveDraw::native);
    let held = draw.and_then(LiveDraw::held);
    let following = state.is_some_and(|s| s.hold == LiveHoldPhase::Following);
    let available = model.live_edit_dispatch_available();
    let hold = available
        && following
        && state.is_some_and(|s| {
            s.running
                && !s.cancellationrequested
                && s.capture.mode == LiveCaptureMode::Processing
                && s.admittedmodel.is_some()
        });
    let settings = model
        .settings_snapshot
        .as_ref()
        .map(|s| &s.settingsstate.workflows.live.samples);
    let destination = settings.is_some_and(|samples| !samples.destination.is_empty());
    let crop = settings.map_or(0, |samples| samples.learningcrop);
    let settled = draft.is_none_or(|live| live.samples.learningcrop == crop);
    let keep = held.zip(state).filter(|(_, state)| {
        available
            && settled
            && destination
            && state
                .heldcatalog
                .as_ref()
                .is_some_and(|catalog| catalog.revision != 0 && catalog.saveerror.is_empty())
            && state.savegeometry.phase == LiveSaveGeometryPhase::Ready
            && matches!(
                state.collection.phase,
                LiveCollectionPhase::Idle | LiveCollectionPhase::Collecting
            )
    });
    let review = model
        .annotation
        .snapshot
        .as_ref()
        .filter(|a| !a.busy && !model.has_pending(ApplicationIntentEndpoint::AnnotationRefine));
    let refine = held
        .zip(review)
        .zip(state)
        .filter(|(_, state)| {
            settled && (crop == 0 || state.savegeometry.phase == LiveSaveGeometryPhase::Ready)
        })
        .map(|((image, annotation), state)| {
            Message::Refine(AnnotationRefineRequest {
                source: image.frame.clone(),
                epoch: annotation.inputdocumentepoch,
                hold: state.heldselection,
            })
        });
    let held_frame = drawn
        .filter(|i| hold && i.analyzed)
        .map(|_| Message::HoldDrawn);
    let next = hold.then_some(Message::Command(super::Command::Hold(None)));
    let resume = (state.is_some() && available && !following)
        .then_some(Message::Command(super::Command::Resume));
    let capture = LiveRetention {
        state,
        available,
        destination,
        review: review.is_some(),
        held: held.is_some(),
        keep: keep.is_some(),
        crop,
        catalog_error: state
            .and_then(|s| s.heldcatalog.as_ref())
            .map_or("", |c| c.saveerror.as_str()),
    };
    let keep = keep.map(|(i, _)| Message::Command(super::Command::Keep(i.frame.clone())));
    live_retention::view(capture, held_frame, next, resume, keep, refine)
}

/// Identifies the first unmet condition for starting collection.
#[derive(Clone, Copy, PartialEq)]
pub(crate) enum SampleWait {
    /// All checked prerequisites allow collection to start.
    Ready,
    /// Edit dispatch is unavailable or the crop choice is unsettled.
    Operation,
    /// A sample output directory is required.
    Destination,
    /// Live must be running in processing mode.
    Processing,
    /// No model has been admitted for capture.
    Model,
    /// The catalog lacks a published revision.
    Catalog,
    /// The current catalog reports a save error.
    CatalogError,
    /// The save geometry has yet to become ready.
    Geometry,
    /// Previously collected samples are still draining.
    Draining,
}

impl SampleWait {
    /// Evaluate start prerequisites in display order, reporting the first blocker.
    fn admission(s: &LiveSnapshot, live: &LiveViewState, available: bool) -> Self {
        if !available {
            Self::Operation
        } else if live.samples.destination.is_empty() {
            Self::Destination
        } else if !s.running || s.capture.mode != LiveCaptureMode::Processing {
            Self::Processing
        } else if s.admittedmodel.is_none() {
            Self::Model
        } else if s.catalog.revision == 0 {
            Self::Catalog
        } else if !s.catalog.saveerror.is_empty() {
            Self::CatalogError
        } else if s.savegeometry.phase != LiveSaveGeometryPhase::Ready {
            Self::Geometry
        } else if s.collection.phase == LiveCollectionPhase::Draining {
            Self::Draining
        } else {
            Self::Ready
        }
    }
}

/// Supplies collection toggle state and progress even while start is blocked.
pub(crate) struct Collection {
    /// Whether collection is preparing or already collecting.
    pub(crate) active: bool,
    /// Whether the current state permits starting or stopping collection.
    pub(crate) enabled: bool,
    /// Number of samples reported saved by the runtime.
    pub(crate) saved: u64,
    /// Start condition to explain beside the collection control.
    pub(crate) wait: SampleWait,
}

impl Collection {
    /// Allow an active collection to stop when dispatch is available even if start prerequisites
    /// lapse.
    pub(super) fn project(model: &ApplicationModel, live: &LiveViewState) -> Self {
        let available = model.live_edit_dispatch_available();
        let Some(s) = model.live_snapshot.as_ref() else {
            return Self {
                active: false,
                enabled: false,
                saved: 0,
                wait: SampleWait::Processing,
            };
        };
        let active = matches!(
            s.collection.phase,
            LiveCollectionPhase::Preparing | LiveCollectionPhase::Collecting
        );
        let settled = model.settings_snapshot.as_ref().is_none_or(|settings| {
            settings.settingsstate.workflows.live.samples.learningcrop == live.samples.learningcrop
        });
        let wait = SampleWait::admission(s, live, available && settled);
        Self {
            active,
            enabled: available && (active || wait == SampleWait::Ready),
            saved: s.collection.saved,
            wait,
        }
    }

    /// Request collection start when selected and stop when cleared.
    pub(super) fn toggle(enabled: bool) -> Message {
        Message::Command(if enabled {
            super::Command::StartCollection
        } else {
            super::Command::StopCollection
        })
    }
}

/// Represents the full frame or a crop matched to a learning profile.
#[derive(Clone, Debug, PartialEq)]
pub(crate) struct SampleTarget {
    /// One-based source crop position, with zero reserved for full image.
    pub(crate) number: u32,
    /// Visible profile label or full-image caption.
    pub(crate) name: String,
    /// Crop width in pixels, zero for the full-image option.
    pub(crate) size: u32,
}

/// Resolves the selected learning crop to its model and output directory.
pub(crate) struct SampleProfile<'a> {
    /// Borrowed profile matched by crop dimensions.
    pub(crate) definition: &'a LearningProfileDefinition,
    /// Model slot receiving this crop, defaulting to zero without a capture route.
    pub(crate) slot: u32,
    /// Slot caption or an unavailable marker when no slot matches.
    pub(crate) model: &'a str,
    /// Sample destination extended by the profile key.
    pub(crate) directory: String,
}

/// List the full frame and matching crops, preserving original numbering across unmatched profile
/// gaps.
fn targets<'a>(
    model: &'a ApplicationModel,
    live: &LiveViewState,
    slots: Option<&'a super::slots::Slots<'_>>,
) -> (Vec<SampleTarget>, Option<SampleProfile<'a>>) {
    let capture = model
        .live_snapshot
        .as_ref()
        .filter(|s| s.running)
        .map(|s| &s.capture);
    let count = capture.map_or(live.captureregions.len(), |capture| {
        if capture.fullsource {
            0
        } else {
            capture.regions.len()
        }
    });
    let mut choices = Vec::with_capacity(count + 1);
    choices.push(SampleTarget {
        number: 0,
        name: "Full image".into(),
        size: 0,
    });
    let mut selected = None;
    for index in 0..count {
        let (width, height, slot) = if let Some(capture) = capture {
            let region = &capture.regions[index];
            (
                region.width,
                region.height,
                capture.routes.get(index).map_or(0, |route| route.slot),
            )
        } else {
            let crop = &live.captureregions[index];
            (crop.extent.width, crop.extent.height, crop.route.slot)
        };
        let Some(details) = learning_profiles::for_crop(model, width, height) else {
            continue;
        };
        // Preserve the original crop number across gaps in the list of matching profiles.
        let number = index as u32 + 1;
        choices.push(SampleTarget {
            number,
            name: details.label.clone(),
            size: width,
        });
        if number == live.samples.learningcrop {
            selected = Some(SampleProfile {
                definition: details,
                slot,
                model: slots
                    .and_then(|slots| slots.rows.iter().find(|row| row.choice.slot == slot))
                    .map_or("Unavailable", |row| row.choice.name.as_str()),
                directory: format!(
                    "{}/{}",
                    live.samples.destination.trim_end_matches('/'),
                    details.key
                ),
            });
        }
    }
    (choices, selected)
}

/// Combines sample output controls with profile and collection availability.
pub(crate) struct LiveSamples<'a> {
    /// Current Live snapshot borrowed for collection and geometry feedback.
    pub(crate) state: Option<&'a LiveSnapshot>,
    /// Draft sample configuration displayed in the panel.
    pub(crate) settings: &'a LiveSampleSettings,
    /// Whether sample settings accept changes.
    pub(crate) editable: bool,
    /// Whether a settled crop and settings state permit switching or recovering an unavailable
    /// target.
    pub(crate) choose_crop: bool,
    /// Choice matching the draft crop number, absent if it no longer resolves.
    pub(crate) target: Option<SampleTarget>,
    /// Matched learning profile for a numbered crop.
    pub(crate) profile: Option<SampleProfile<'a>>,
    /// Display values derived from the selected profile definition.
    pub(crate) details: Option<ProfileDetails>,
    /// Generated output size choices with the current policy marked.
    pub(crate) sizes: Choices<LiveSaveSize>,
    /// Available resize methods with the draft preference selected.
    pub(crate) modes: Choices<LiveResizePreference>,
    /// Schema limits for custom saved width in pixels.
    pub(crate) width: SettingsLeafConstraint,
    /// Schema limits for custom saved height in pixels.
    pub(crate) height: SettingsLeafConstraint,
    /// Stable settings field ID for the compiled bin picker.
    pub(crate) bin: u64,
    /// Stable settings field ID for the sample directory picker.
    pub(crate) destination: u64,
    /// Whether editing and dialog availability permit choosing a compiled bin.
    pub(crate) choose_bin: bool,
    /// Whether the destination dialog can be opened for Live.
    pub(crate) choose_destination: bool,
    /// Background crop rules that also save false positives.
    pub(crate) included: usize,
    /// Total crop rules marked as background.
    pub(crate) backgrounds: usize,
    /// Current collection count, toggle permissions and start blocker.
    pub(crate) collection: Collection,
}

impl crate::studio::Page for LiveSamples<'_> {
    /// Scope sample controls and file dialogs to Live.
    const FEATURE: FeatureId = FeatureId::Live;
}

/// Render sample targets, output constraints and collection actions from the draft and active
/// capture.
pub(super) fn view<'a>(
    model: &'a ApplicationModel,
    live: &'a LiveViewState,
    slots: Option<&super::slots::Slots<'_>>,
    enabled: bool,
) -> Element<'a, Message> {
    use crate::studio::live_samples::{self, Action};
    let dialog = |id| {
        enabled
            && FILE_DIALOGS
                .iter()
                .find(|f| f.stable_field_id == id)
                .is_some_and(|f| model.file_dialog_open_available(f, FeatureId::Live))
    };
    let bin = constraint_workflowslivesamplesbinoverride().stable_field_id;
    let destination = constraint_workflowslivesamplesdestination().stable_field_id;
    let (backgrounds, included) = live
        .policy
        .crops
        .iter()
        .filter(|rule| rule.background)
        .fold((0, 0), |(n, saved), rule| {
            (n + 1, saved + usize::from(rule.savefalsepositives))
        });
    let settings = &live.samples;
    let (options, profile) = targets(model, live, slots);
    let target = options
        .iter()
        .find(|option| option.number == settings.learningcrop)
        .cloned();
    live_samples::view(
        &live_samples::State::default(),
        &LiveSamples {
            state: model.live_snapshot.as_ref(),
            settings,
            editable: enabled,
            choose_crop: enabled
                && !model.native_settings_unsettled()
                && !model.live_crop_changing()
                && (options.len() > 1 || target.is_none()),
            target,
            details: profile.as_ref().map(|p| ProfileDetails::from(p.definition)),
            profile,
            sizes: Choices::new(LIVE_SAVE_SIZE_VALUES, Some(settings.size)),
            modes: Choices::new(LIVE_RESIZE_PREFERENCE_VALUES, Some(settings.resize)),
            width: constraint_workflowslivesamplescustomwidth(),
            height: constraint_workflowslivesamplescustomheight(),
            bin,
            destination,
            choose_bin: dialog(bin),
            choose_destination: dialog(destination),
            backgrounds,
            included,
            collection: Collection::project(model, live),
        },
        options,
    )
    .map(|action| match action {
        Action::SamplesCrop(target) => Message::SampleEdit(Edit::Crop(target.number)),
        Action::SamplesEdit(edit) => Message::SampleEdit(edit),
        Action::SamplesDialog(id) => Message::Dialog(id),
        Action::SamplesCollect(enabled) => Collection::toggle(enabled),
    })
}

#[cfg(test)]
#[test]
fn sample_targets_keep_capture_numbers_and_require_both_dimensions() {
    let mut model = crate::view_model::test_support::bootstrapped();
    let settings = model.settings_snapshot.as_ref().unwrap();
    let mut live = settings.settingsstate.workflows.live.clone();
    let state = model.live_snapshot.as_mut().unwrap();
    state.running = true;
    state.capture.fullsource = false;
    state.capture.regions = [(640, 640), (350, 349), (100, 100), (350, 350)]
        .into_iter()
        .map(|(width, height)| VisualRegion {
            x: 0,
            y: 0,
            width,
            height,
        })
        .collect();
    state.capture.routes.clear();
    live.samples.learningcrop = 3;
    live.samples.destination = "./samples/".into();
    let (options, selected) = targets(&model, &live, None);
    assert_eq!(
        options.iter().map(|o| o.number).collect::<Vec<_>>(),
        [0, 1, 3, 4]
    );
    let selected = selected.unwrap();
    assert_eq!(selected.definition.key, "hud");
    assert_eq!(
        ProfileDetails::from(selected.definition).resolution,
        Some(312)
    );
    assert_eq!(selected.directory, "./samples/hud");
    assert_eq!(selected.slot, 0);
    live.samples.learningcrop = 2;
    assert!(targets(&model, &live, None).1.is_none());
    model.live_snapshot.as_mut().unwrap().capture.fullsource = true;
    assert_eq!(targets(&model, &live, None).0.len(), 1);

    let mut draft = crate::view::settings::installed_settings_model();
    assert!(matches!(
        edit(&mut draft, Edit::Crop(4)),
        Ok(Outcome::SettingsEdited(
            crate::view::settings::EditSchedule::FlushNow
        ))
    ));
    let request = draft.take_request(Default::default()).unwrap();
    assert_eq!(
        request.updates,
        [update_workflowslivesampleslearningcrop(4)]
    );
}
