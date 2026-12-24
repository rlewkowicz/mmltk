use super::{Message, Outcome};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::settings::{EditCadence, SettingsModel};
use crate::view::shared::Choices;
use crate::view_model::{ApplicationModel, LiveDraw};

#[derive(Debug, Clone)]
pub enum Edit {
    Size(LiveSaveSize),
    Resize(LiveResizePreference),
    Width(u32),
    Height(u32),
    ResetBin,
}

pub(super) fn edit(settings: &mut SettingsModel, edit: Edit) -> Result<Outcome, String> {
    let cadence = match edit {
        Edit::Width(_) | Edit::Height(_) => EditCadence::Debounced,
        _ => EditCadence::Immediate,
    };
    settings
        .edit(cadence, |draft| match edit {
            Edit::Size(v) => edit_workflowslivesamplessize(draft, v),
            Edit::Resize(v) => edit_workflowslivesamplesresize(draft, v),
            Edit::Width(v) => edit_workflowslivesamplescustomwidth(draft, v),
            Edit::Height(v) => edit_workflowslivesamplescustomheight(draft, v),
            Edit::ResetBin => edit_workflowslivesamplesbinoverride(draft, String::new()),
        })
        .map(Outcome::SettingsEdited)
}

pub(crate) struct LiveRetention<'a> {
    pub(crate) state: Option<&'a LiveSnapshot>,
    pub(crate) available: bool,
    pub(crate) destination: bool,
    pub(crate) review: bool,
    pub(crate) held: bool,
    pub(crate) keep: bool,
    pub(crate) catalog_error: &'a str,
}

pub(super) fn retention<'a>(
    model: &'a ApplicationModel,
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
    let destination = model.settings_snapshot.as_ref().is_some_and(|s| {
        !s.settingsstate
            .workflows
            .live
            .samples
            .destination
            .is_empty()
    });
    let keep = held.zip(state).filter(|(_, state)| {
        available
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
        catalog_error: state
            .and_then(|s| s.heldcatalog.as_ref())
            .map_or("", |c| c.saveerror.as_str()),
    };
    let keep = keep.map(|(i, _)| Message::Command(super::Command::Keep(i.frame.clone())));
    live_retention::view(capture, held_frame, next, resume, keep, refine)
}

#[derive(Clone, Copy, PartialEq)]
pub(crate) enum SampleWait {
    Ready,
    Operation,
    Destination,
    Processing,
    Model,
    Catalog,
    CatalogError,
    Geometry,
    Draining,
}

impl SampleWait {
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

pub(crate) struct Collection {
    pub(crate) active: bool,
    pub(crate) enabled: bool,
    pub(crate) saved: u64,
    pub(crate) wait: SampleWait,
}

impl Collection {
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
        let wait = SampleWait::admission(s, live, available);
        Self {
            active,
            enabled: available && (active || wait == SampleWait::Ready),
            saved: s.collection.saved,
            wait,
        }
    }

    pub(super) fn toggle(enabled: bool) -> Message {
        Message::Command(if enabled {
            super::Command::StartCollection
        } else {
            super::Command::StopCollection
        })
    }
}

pub(crate) struct LiveSamples<'a> {
    pub(crate) state: Option<&'a LiveSnapshot>,
    pub(crate) settings: &'a LiveSampleSettings,
    pub(crate) editable: bool,
    pub(crate) sizes: Choices<LiveSaveSize>,
    pub(crate) modes: Choices<LiveResizePreference>,
    pub(crate) width: SettingsLeafConstraint,
    pub(crate) height: SettingsLeafConstraint,
    pub(crate) bin: u64,
    pub(crate) destination: u64,
    pub(crate) choose_bin: bool,
    pub(crate) choose_destination: bool,
    pub(crate) included: usize,
    pub(crate) backgrounds: usize,
    pub(crate) collection: Collection,
}

impl crate::studio::Page for LiveSamples<'_> {
    const FEATURE: FeatureId = FeatureId::Live;
}

pub(super) fn view<'a>(
    model: &'a ApplicationModel,
    live: &'a LiveViewState,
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
    live_samples::view(
        &live_samples::State::default(),
        &LiveSamples {
            state: model.live_snapshot.as_ref(),
            settings,
            editable: enabled,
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
    )
    .map(|action| match action {
        Action::SamplesEdit(edit) => Message::SampleEdit(edit),
        Action::SamplesDialog(id) => Message::Dialog(id),
        Action::SamplesCollect(enabled) => Collection::toggle(enabled),
    })
}
