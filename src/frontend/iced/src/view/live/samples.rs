use super::{Message, Outcome};
use crate::fluent_theme::Element;
use crate::generated::*;
use crate::view::settings::{EditCadence, SettingsModel};
use crate::view::shared::{
    controls::{choice, grid},
    status_text,
};
use crate::view_model::{ApplicationModel, LiveDraw};
use iced::widget::{column, container, text};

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

fn dimension(
    label: &'static str,
    value: u32,
    fact: SettingsLeafConstraint,
    available: bool,
    change: fn(u32) -> Edit,
) -> Element<'static, Message> {
    let input = move |v| Message::SampleEdit(change(v));
    let low = fact.minimum.map_or(1, |v| v as u32);
    let high = fact.maximum.map_or(u32::MAX, |v| v as u32);
    crate::view::workflow::fields::labeled_field(
        label,
        iced_aw::number_input(&value, low..=high, input)
            .id(fact.stable_field_id.to_string())
            .ignore_scroll(true)
            .ignore_buttons(true)
            .width(crate::view::workflow::fields::NUMBER_WIDTH)
            .on_input_maybe(available.then_some(input))
            .into(),
    )
}

pub(super) fn retention<'a>(
    model: &'a ApplicationModel,
    draw: Option<&LiveDraw<'_>>,
) -> Element<'a, Message> {
    let Some(state) = &model.live_snapshot else {
        return column![].into();
    };
    let drawn = draw.and_then(LiveDraw::native);
    let held = draw.and_then(LiveDraw::held);
    let following = state.hold == LiveHoldPhase::Following;
    let available = model.live_edit_dispatch_available();
    let hold = available
        && following
        && state.running
        && !state.cancellationrequested
        && state.capture.mode == LiveCaptureMode::Processing
        && state.admittedmodel.is_some();
    let destination = model.settings_snapshot.as_ref().is_some_and(|s| {
        !s.settingsstate
            .workflows
            .live
            .samples
            .destination
            .is_empty()
    });
    let keep = held.filter(|_| {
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
    let refine = held.zip(review).map(|(image, annotation)| {
        Message::Refine(AnnotationRefineRequest {
            source: image.frame.clone(),
            epoch: annotation.inputdocumentepoch,
            hold: state.heldselection,
        })
    });
    let button =
        |id: &str, label: &str, action| choice(format!("live.sample.{id}"), label, false, action);
    let actions = grid(145.0, 5).extend([
        button(
            "hold",
            "Hold drawn frame",
            drawn
                .filter(|i| hold && i.analyzed)
                .map(|i| Message::Command(super::Command::Hold(Some(i.frame.clone())))),
        ),
        button(
            "next",
            "Hold next analysis",
            hold.then_some(Message::Command(super::Command::Hold(None))),
        ),
        button(
            "resume",
            "Resume",
            (available && !following).then_some(Message::Command(super::Command::Resume)),
        ),
        button(
            "keep",
            "Keep",
            keep.map(|i| Message::Command(super::Command::Keep(i.frame.clone()))),
        ),
        button("refine", "Refine in Annotation", refine),
    ]);
    let status = if state.hold == LiveHoldPhase::Next {
        "Waiting for the next analyzed frame"
    } else if !following && held.is_none() {
        "Waiting for the held frame to be drawn"
    } else if !available {
        "Waiting for the current Live operation"
    } else if following && state.admittedmodel.is_none() {
        "Enable a model to hold an analyzed frame"
    } else if following {
        "Hold an analyzed frame to keep or refine it"
    } else if !destination {
        "Choose a destination to keep this sample"
    } else if let Some(catalog) = state
        .heldcatalog
        .as_ref()
        .filter(|c| !c.saveerror.is_empty())
    {
        catalog.saveerror.as_str()
    } else if state.heldcatalog.is_none() {
        "Waiting for the held sample catalog"
    } else if state.collection.phase == LiveCollectionPhase::Failed
        && !state.collection.detail.is_empty()
    {
        state.collection.detail.as_str()
    } else if !matches!(
        state.collection.phase,
        LiveCollectionPhase::Idle | LiveCollectionPhase::Collecting
    ) {
        "Wait for the sample writer to become available"
    } else if keep.is_none() {
        "Wait for a resolved save destination to keep this frame"
    } else if review.is_none() {
        "Waiting for the Annotation document"
    } else {
        "Editing held pixels · capture continues"
    };
    column![actions, status_text(status)].spacing(4).into()
}

fn collection_reason<'a>(model: &'a ApplicationModel, live: &'a LiveViewState) -> &'a str {
    let Some(s) = &model.live_snapshot else {
        return "Waiting for capture settings";
    };
    if !model.live_edit_dispatch_available() {
        "Waiting for the current Live operation"
    } else if live.samples.destination.is_empty() {
        "Choose a destination for the samples"
    } else if !s.running || s.capture.mode != LiveCaptureMode::Processing {
        "Apply a capture crop to collect samples"
    } else if s.admittedmodel.is_none() {
        "Enable a model and wait for readiness"
    } else if s.catalog.revision == 0 {
        "Waiting for the active model catalog"
    } else if !s.catalog.saveerror.is_empty() {
        s.catalog.saveerror.as_str()
    } else if s.savegeometry.phase != LiveSaveGeometryPhase::Ready {
        if s.savegeometry.detail.is_empty() {
            "Resolving saved image geometry"
        } else {
            &s.savegeometry.detail
        }
    } else if s.collection.phase == LiveCollectionPhase::Draining {
        "Finishing previously admitted samples"
    } else {
        ""
    }
}

pub(super) fn save_fps<'a>(
    model: &'a ApplicationModel,
    live: &'a LiveViewState,
) -> Element<'a, Message> {
    let active = model.live_snapshot.as_ref().is_some_and(|s| {
        matches!(
            s.collection.phase,
            LiveCollectionPhase::Preparing | LiveCollectionPhase::Collecting
        )
    });
    let control = crate::view::shared::identified(
        "live.samples.save_fps",
        crate::view::workflow::fields::toggle(
            "Save FPs",
            active,
            model.live_edit_dispatch_available()
                && (active || collection_reason(model, live).is_empty()),
            |enabled| {
                Message::Command(if enabled {
                    super::Command::StartCollection
                } else {
                    super::Command::StopCollection
                })
            },
        ),
    );
    let saved = model
        .live_snapshot
        .as_ref()
        .map_or(0, |s| s.collection.saved);
    grid(100.0, 2)
        .push(control)
        .push(
            container(
                text(format!("{saved} images saved"))
                    .size(12)
                    .font(iced::Font::MONOSPACE),
            )
            .id("live.samples.saved")
            .width(iced::Length::Shrink)
            .align_x(iced::alignment::Horizontal::Right),
        )
        .into()
}

pub(super) fn view<'a>(
    model: &'a ApplicationModel,
    live: &'a LiveViewState,
    enabled: bool,
) -> Element<'a, Message> {
    let Some(s) = &model.live_snapshot else {
        return status_text("Waiting for capture settings").into();
    };
    let settings = &live.samples;
    let geometry = &s.savegeometry;
    let collection = &s.collection;
    let mut size = column![text("Saved image size")].spacing(6);
    size = size.push(
        LIVE_SAVE_SIZE_VALUES
            .iter()
            .fold(grid(106.0, 3), |row, &v| {
                row.push(choice(
                    format!("live.samples.size.{v:?}"),
                    match v {
                        LiveSaveSize::MatchDataset => "Match compiled dataset",
                        LiveSaveSize::Capture => "Capture size",
                        LiveSaveSize::Custom => "Custom",
                    },
                    settings.size == v,
                    enabled.then_some(Message::SampleEdit(Edit::Size(v))),
                ))
            }),
    );
    if settings.size == LiveSaveSize::Custom {
        size = size.push(grid(100.0, 2).extend([
            dimension(
                "Saved width",
                settings.custom.width,
                constraint_workflowslivesamplescustomwidth(),
                enabled,
                Edit::Width,
            ),
            dimension(
                "Saved height",
                settings.custom.height,
                constraint_workflowslivesamplescustomheight(),
                enabled,
                Edit::Height,
            ),
        ]));
    }
    let resize = column![text("Resize geometry")].spacing(6).push(
        LIVE_RESIZE_PREFERENCE_VALUES
            .iter()
            .fold(grid(106.0, 3), |row, &v| {
                row.push(choice(
                    format!("live.samples.resize.{v:?}"),
                    match v {
                        LiveResizePreference::MatchDataset => "Match dataset",
                        LiveResizePreference::Letterbox => "Letterbox",
                        LiveResizePreference::Stretch => "Stretch",
                    },
                    settings.resize == v,
                    enabled.then_some(Message::SampleEdit(Edit::Resize(v))),
                ))
            }),
    );
    let dialog = |fact: SettingsLeafConstraint, label: &str| {
        let id = fact.stable_field_id;
        let available = FILE_DIALOGS
            .iter()
            .find(|f| f.stable_field_id == id)
            .is_some_and(|f| model.file_dialog_open_available(f, FeatureId::Live));
        choice(
            format!("dialog.{id}"),
            label,
            false,
            (available && enabled).then_some(Message::Dialog(id)),
        )
    };
    let bin = column![]
        .spacing(5)
        .push(status_text(format!(
            "Compiled bin · {}{}",
            if geometry.source.compiledsource.is_empty() {
                "None"
            } else {
                &geometry.source.compiledsource
            },
            geometry
                .binextent
                .as_ref()
                .map_or(String::new(), |e| format!(" · {} × {}", e.width, e.height))
        )))
        .push(
            grid(132.0, 2).extend([
                dialog(constraint_workflowslivesamplesbinoverride(), "Select bin"),
                choice(
                    "live.samples.bin.reset".into(),
                    "Use selected dataset",
                    false,
                    (enabled && !settings.binoverride.is_empty())
                        .then_some(Message::SampleEdit(Edit::ResetBin)),
                ),
            ]),
        );
    let destination = column![]
        .spacing(5)
        .push(status_text(format!(
            "Destination · {}",
            settings.destination
        )))
        .push(dialog(
            constraint_workflowslivesamplesdestination(),
            "Choose destination",
        ));
    let available = model.live_edit_dispatch_available();
    let active = matches!(
        collection.phase,
        LiveCollectionPhase::Preparing | LiveCollectionPhase::Collecting
    );
    let reason = collection_reason(model, live);
    let backgrounds = live
        .policy
        .crops
        .iter()
        .filter(|rule| rule.background)
        .count();
    let included = live
        .policy
        .crops
        .iter()
        .filter(|rule| rule.background && rule.savefalsepositives)
        .count();
    let mut fields = column![
        grid(340.0, 2).push(size).push(resize),
        grid(340.0, 2).push(bin).push(destination)
    ]
    .spacing(8)
    .push(status_text(
        if geometry.phase == LiveSaveGeometryPhase::Ready {
            format!(
                "Saved images · {} × {} · {:?}",
                geometry.extent.width, geometry.extent.height, geometry.resize
            )
        } else {
            format!("Save size {:?} · {}", geometry.phase, geometry.detail)
        },
    ))
    .push(
        text(if backgrounds == 0 {
            "Collection uses the background rectangles in Regions".to_owned()
        } else {
            format!("Background crops · {included} of {backgrounds} included in saves")
        })
        .size(12),
    )
    .push(
        grid(142.0, 2).extend([
            choice(
                "live.samples.start".into(),
                "Start collection",
                false,
                (!active && reason.is_empty())
                    .then_some(Message::Command(super::Command::StartCollection)),
            ),
            choice(
                "live.samples.stop".into(),
                "Stop collection",
                false,
                (active && available).then_some(Message::Command(super::Command::StopCollection)),
            ),
        ]),
    )
    .push(
        container(status_text(format!(
            "{:?} · {} published · {} pending · {} failed",
            collection.phase, collection.saved, collection.pending, collection.failed
        )))
        .id("live.samples.pending"),
    );
    if !reason.is_empty() {
        fields = fields.push(status_text(reason));
    }
    if collection.pressure {
        fields = fields.push(
            container(status_text("Storage pressure · model submissions waiting"))
                .id("live.samples.pressure"),
        );
    }
    if !collection.detail.is_empty() {
        fields = fields
            .push(container(status_text(collection.detail.as_str())).id("live.samples.failure"));
    }
    if !collection.segmentpath.is_empty() {
        fields = fields.push(status_text(format!(
            "Compilable segment · {}",
            collection.segmentpath
        )));
    }
    if let Some(last) = &collection.last {
        fields = fields.push(status_text(format!(
            "Last frame {}/{} · {:?} · segment {} #{} · {:?}",
            last.frame.session,
            last.frame.sequence,
            last.origin,
            last.segment,
            last.ordinal,
            last.disposition
        )));
    }
    for item in &collection.outstanding {
        fields = fields.push(status_text(format!(
            "Frame {}/{} · segment {} #{} · {:?}",
            item.frame.session, item.frame.sequence, item.segment, item.ordinal, item.disposition
        )));
    }
    container(fields).id("live.samples").into()
}
