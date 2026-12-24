use crate::fluent_theme::Element;
use crate::generated::{self, AnnotationSetupAction, FeatureId};
use crate::studio::annotation_timeline::{self as site, Action};

pub(crate) struct AnnotationTimeline<'a> {
    pub(crate) state: Option<&'a generated::AnnotationUiState>,
    pub(crate) available: bool,
}

impl crate::studio::Page for AnnotationTimeline<'_> {
    const FEATURE: FeatureId = FeatureId::Annotate;
}

pub(crate) struct TimelineAction {
    pub(crate) id: String,
    pub(crate) action: AnnotationSetupAction,
}

impl AnnotationTimeline<'_> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = TimelineAction> {
        generated::ANNOTATION_SETUP_ACTION_VALUES
            .iter()
            .copied()
            .map(|action| TimelineAction {
                id: format!("annotation.timeline.{action:?}").to_ascii_lowercase(),
                action,
            })
    }
}

#[derive(Debug, Clone)]
pub enum Message {
    Action(crate::generated::AnnotationSetupAction),
}

#[derive(Debug, Clone)]
pub(super) enum Outcome {
    EditRequested(crate::generated::AnnotationEditRequest),
}

#[derive(Default)]
pub(super) struct Component;

impl Component {
    pub(super) fn update(&mut self, message: Message) -> Outcome {
        match message {
            Message::Action(action) => {
                Outcome::EditRequested(crate::generated::AnnotationEditRequest {
                    edit: crate::generated::AnnotationEdit::AnnotationSetupEdit(
                        crate::generated::AnnotationSetupEdit { action },
                    ),
                })
            }
        }
    }

    pub(super) fn view<'a>(
        &'a self,
        model: &'a crate::view_model::AnnotationModel,
        available: bool,
    ) -> Element<'a, Message> {
        let timeline = AnnotationTimeline {
            state: model.snapshot.as_ref().map(|snapshot| &snapshot.ui),
            available,
        };
        site::view(&site::State::default(), &timeline)
            .map(|Action::TimelineAction(action)| Message::Action(action))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view::annotation::tests::Controls;

    #[test]
    fn timeline_buttons_require_navigation_and_dispatch_only_when_editable() {
        use AnnotationSetupAction::*;
        let mut controls = Controls::new(910.0);
        let mut timeline = Component;
        let mut model = crate::view_model::test_support::bootstrapped();
        let snapshot = model.annotation.snapshot.as_mut().unwrap();
        snapshot.ui.documentrevision = 3;
        snapshot.ui.scene.frameready = true;
        snapshot.ui.scene.frameindex = 7;
        snapshot.ui.scene.framewidth = 640;
        snapshot.ui.scene.frameheight = 480;
        snapshot.ui.sourcenavigationavailable = false;
        let still = controls.inspect(timeline.view(&model.annotation, true));
        assert_eq!(
            still.texts().collect::<Vec<_>>(),
            ["Still image · Frame 7 · 640 × 480"]
        );

        // Imported stills have no provider. Exercise the navigation capability at
        // its presentation boundary without assuming the native edit succeeds.
        model
            .annotation
            .snapshot
            .as_mut()
            .unwrap()
            .ui
            .sourcenavigationavailable = true;
        for editable in [false, true] {
            model.annotation.snapshot.as_mut().unwrap().ready = editable;
            let available = model.annotation_edit_available();
            assert_eq!(available, editable);
            let panel = controls.inspect(timeline.view(&model.annotation, available));
            assert_eq!(panel.first_text(), Some("Timeline · Frame 7 · 640 × 480"));
            for &action in generated::ANNOTATION_SETUP_ACTION_VALUES {
                let (id, label) = match action {
                    StartLive => ("annotation.timeline.startlive", "Start live input"),
                    StopLive => ("annotation.timeline.stoplive", "Stop live input"),
                    ReloadFrame => ("annotation.timeline.reloadframe", "Reload frame"),
                    PreviousFrame => ("annotation.timeline.previousframe", "Previous frame"),
                    NextFrame => ("annotation.timeline.nextframe", "Next frame"),
                };
                assert!(still.region_width(id).is_none());
                assert_eq!(panel.text_under(id), Some(label));
                let event = controls.click(timeline.view(&model.annotation, available), id);
                let edit = event.map(|event| {
                    let Outcome::EditRequested(request) = timeline.update(event);
                    request.edit
                });
                assert_eq!(
                    edit,
                    editable.then_some(generated::AnnotationEdit::AnnotationSetupEdit(
                        generated::AnnotationSetupEdit { action }
                    )),
                    "{id}"
                );
            }
        }
    }

    #[test]
    fn every_generated_timeline_action_maps_to_one_typed_edit() {
        let mut component = Component;
        for action in crate::generated::ANNOTATION_SETUP_ACTION_VALUES {
            let Outcome::EditRequested(request) = component.update(Message::Action(*action));
            let crate::generated::AnnotationEdit::AnnotationSetupEdit(edit) = request.edit else {
                panic!("typed timeline edit")
            };
            assert_eq!(edit.action, *action);
        }
    }
}
