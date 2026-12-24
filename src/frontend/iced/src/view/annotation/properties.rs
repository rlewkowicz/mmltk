use super::sidebar::{ColorRangeDraft, Component, Message, swatch};
use crate::fluent_theme::Element;
use crate::generated::{
    self, AnnotationColorChannel, AnnotationColorRangeMember, AnnotationHandleRole,
    AnnotationObject, AnnotationShape, AnnotationSidebarCommand, AnnotationUiState,
};
use crate::studio::annotation_properties::{self as site, Action};
use crate::view::shared::Choices;
use crate::view_model::AnnotationModel;

pub(crate) struct AnnotationProperties<'a> {
    pub(crate) snapshot: Option<&'a generated::AnnotationSnapshot>,
    pub(crate) active: Option<Category<'a>>,
    pub(crate) classes: Option<Classes<'a>>,
    pub(crate) selected: bool,
    pub(crate) selected_enabled: bool,
    pub(crate) category: &'a str,
    pub(crate) available: bool,
    pub(crate) focused: bool,
    pub(crate) stop: bool,
    pub(crate) add: bool,
    pub(crate) clear: bool,
    pub(crate) spline: Option<Spline<'a>>,
    pub(crate) skeleton: Option<Skeleton<'a>>,
    pub(crate) mask: Option<Mask<'a>>,
    pub(crate) apply_handle: bool,
    pub(crate) apply_colors: bool,
}

impl crate::studio::Page for AnnotationProperties<'_> {
    const FEATURE: generated::FeatureId = generated::FeatureId::Annotate;
}

pub(crate) struct Classes<'a> {
    state: &'a AnnotationUiState,
    pub(crate) selected: Option<u16>,
    pub(crate) count: usize,
    pub(crate) objects: usize,
    pub(crate) commands: Commands<'a>,
}

pub(crate) struct Category<'a> {
    pub(crate) index: u16,
    pub(crate) name: &'a str,
    pub(crate) swatch: Option<iced::Color>,
    pub(crate) selected: bool,
}

impl<'a> Classes<'a> {
    fn new(state: &'a AnnotationUiState) -> Self {
        Self {
            state,
            selected: state.editor.selectedcategory,
            count: state.scene.categories.len(),
            objects: state.scene.objects.len(),
            commands: Commands(state),
        }
    }

    fn category(&self, index: usize, name: &'a str) -> Category<'a> {
        Category {
            index: index as u16,
            name,
            swatch: swatch(self.state, index),
            selected: self.selected == Some(index as u16),
        }
    }

    fn active(&self) -> Option<Category<'a>> {
        let scene = &self.state.scene;
        let index = self
            .state
            .editor
            .selectedobject
            .and_then(|index| scene.objects.get(usize::from(index)))
            .map(|object| object.category)
            .or(self.selected)? as usize;
        let active = self.category(index, &scene.categories.get(index)?.value);
        active.swatch.is_some().then_some(active)
    }

    pub(crate) fn iter(&self) -> impl Iterator<Item = Category<'a>> {
        self.state
            .scene
            .categories
            .iter()
            .enumerate()
            .map(|(index, name)| self.category(index, &name.value))
    }
}

pub(crate) struct Commands<'a>(&'a AnnotationUiState);

impl Commands<'_> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = AnnotationSidebarCommand> {
        generated::ANNOTATION_SIDEBAR_COMMAND_VALUES
            .iter()
            .copied()
            .filter(|command| {
                !matches!(
                    command,
                    AnnotationSidebarCommand::Undo | AnnotationSidebarCommand::Redo
                )
            })
            .filter(|command| sidebar_available(self.0, *command))
    }
}

pub(crate) struct Spline<'a> {
    object: &'a AnnotationObject,
    pub(crate) roles: Choices<AnnotationHandleRole>,
    pub(crate) modes: Choices<generated::AnnotationSplineHandleMode>,
    pub(crate) editable: bool,
    pub(crate) x: &'a str,
    pub(crate) y: &'a str,
}

impl Spline<'_> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = u16> {
        self.object
            .splineknots
            .iter()
            .enumerate()
            .map(|(index, _)| index as u16)
    }
}

pub(crate) struct Skeleton<'a> {
    object: &'a AnnotationObject,
    selected: Option<u16>,
}

pub(crate) struct Joint<'a> {
    pub(crate) node: &'a generated::AnnotationSkeletonNode,
    pub(crate) index: u16,
    pub(crate) connection: Option<Connection>,
}

pub(crate) struct Connection {
    pub(crate) first: u16,
    pub(crate) connected: bool,
}

impl<'a> Skeleton<'a> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = Joint<'a>> {
        self.object
            .skeletonnodes
            .iter()
            .enumerate()
            .map(|(index, node)| {
                let second = index as u16;
                let connection =
                    self.selected
                        .filter(|first| *first as usize != index)
                        .map(|first| Connection {
                            first,
                            connected: self.object.skeletonedges.iter().any(|edge| {
                                (edge.source == first && edge.target == second)
                                    || (edge.target == first && edge.source == second)
                            }),
                        });
                Joint {
                    node,
                    index: second,
                    connection,
                }
            })
    }
}

pub(crate) struct Mask<'a> {
    pub(crate) sampling: bool,
    pub(crate) cleanup: &'static [generated::AnnotationMaskCleanup],
    pub(crate) channels: &'static [AnnotationColorChannel],
    draft: &'a Component,
}

pub(crate) struct Range<'a> {
    pub(crate) supported: bool,
    pub(crate) present: bool,
    draft: Option<&'a ColorRangeDraft>,
}

pub(crate) struct ChannelRow<'a> {
    pub(crate) member: AnnotationColorRangeMember,
    draft: &'a ColorRangeDraft,
}

pub(crate) struct Channel<'a> {
    pub(crate) kind: AnnotationColorChannel,
    pub(crate) value: &'a str,
}

impl<'a> Mask<'a> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = Range<'a>> {
        [
            (true, self.draft.mask_sup_draft.as_ref()),
            (false, self.draft.mask_nosup_draft.as_ref()),
        ]
        .into_iter()
        .map(|(supported, draft)| Range {
            supported,
            present: draft.is_some(),
            draft,
        })
    }
}

impl<'a> Range<'a> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = ChannelRow<'a>> {
        self.draft.into_iter().flat_map(|draft| {
            AnnotationColorRangeMember::ALL
                .iter()
                .map(move |&member| ChannelRow { member, draft })
        })
    }
}

impl<'a> ChannelRow<'a> {
    pub(crate) fn iter(&self) -> impl Iterator<Item = Channel<'a>> {
        AnnotationColorChannel::ALL.iter().map(|&kind| Channel {
            kind,
            value: self.draft.text(self.member, kind),
        })
    }
}

pub(super) fn view<'a>(
    inspector: &'a Component,
    model: &'a AnnotationModel,
    available: bool,
    stop: bool,
) -> Element<'a, Message> {
    let snapshot = model.snapshot.as_ref();
    let classes = snapshot.map(|s| Classes::new(&s.ui));
    let apply_handle = available && inspector.handle_target_available(model);
    let data = AnnotationProperties {
        snapshot,
        active: classes.as_ref().and_then(Classes::active),
        selected: inspector.selected_object(model).is_some(),
        selected_enabled: inspector.selected_enabled,
        category: &inspector.category_draft,
        available,
        focused: true,
        stop,
        add: available && !inspector.category_draft.is_empty(),
        clear: available && classes.as_ref().is_some_and(|classes| classes.objects > 0),
        classes,
        spline: inspector
            .selected_shape(model, AnnotationShape::Spline)
            .map(|object| Spline {
                object,
                roles: Choices::new(
                    generated::ANNOTATION_HANDLE_ROLE_VALUES,
                    inspector.pointer_target(model).role,
                ),
                modes: Choices::new(
                    generated::ANNOTATION_SPLINE_HANDLE_MODE_VALUES,
                    Some(inspector.handle_mode),
                ),
                editable: apply_handle && inspector.selected_spline_segment(model).is_some(),
                x: &inspector.handle_x_draft,
                y: &inspector.handle_y_draft,
            }),
        skeleton: inspector
            .selected_shape(model, AnnotationShape::Skeleton)
            .map(|object| Skeleton {
                object,
                selected: snapshot.and_then(|s| s.ui.editor.selectedskeletonjoint),
            }),
        mask: inspector
            .selected_shape(model, AnnotationShape::Mask)
            .map(|_| Mask {
                sampling: inspector.mask_sampling(),
                cleanup: generated::ANNOTATION_MASK_CLEANUP_VALUES,
                channels: AnnotationColorChannel::ALL,
                draft: inspector,
            }),
        apply_handle,
        apply_colors: available,
    };
    site::view(&site::State::default(), &data).map(|action| match action {
        Action::InspectorFocused => Message::TextFocused,
        Action::InspectorCommand(command) => Message::Sidebar(command),
        Action::InspectorSelect(index) => Message::ClassSelected(index),
        Action::InspectorCategory(value) => Message::CategoryDraftChanged(value),
        Action::InspectorAdd => Message::CategoryApplied,
        Action::InspectorEnabled(value) => Message::SelectedObjectEnabled(value),
        Action::InspectorApply(index) => Message::SelectedObjectApplied(index),
        Action::InspectorKnot(index) => Message::SplineSelected(index),
        Action::InspectorRole(role) => Message::HandleSelected(role),
        Action::InspectorMode(mode) => Message::HandleModeChanged(mode),
        Action::InspectorX(value) => Message::HandleXChanged(value),
        Action::InspectorY(value) => Message::HandleYChanged(value),
        Action::InspectorApplyHandle => Message::HandleApplied,
        Action::InspectorJoint(index) => Message::SkeletonSelected(index),
        Action::InspectorConnect(first, second, connected) => Message::SkeletonConnection {
            first,
            second,
            connected,
        },
        Action::InspectorCleanup(operation) => Message::MaskCleanup(operation),
        Action::InspectorSampling(value) => Message::MaskSamplingChanged(value),
        Action::InspectorChannel(supported, member, channel, value) => {
            Message::MaskChannelChanged {
                supported,
                member,
                channel,
                value,
            }
        }
        Action::InspectorApplyColors => Message::MaskColorsRequested,
        Action::InspectorClear => Message::SceneResetRequested,
        Action::InspectorStop => Message::StopRequested,
    })
}

fn selected_shape(state: &crate::generated::AnnotationUiState, shape: AnnotationShape) -> bool {
    state
        .editor
        .selectedobject
        .and_then(|index| state.scene.objects.get(usize::from(index)))
        .is_some_and(|object| object.shape == shape)
}

fn sidebar_available(
    state: &crate::generated::AnnotationUiState,
    command: crate::generated::AnnotationSidebarCommand,
) -> bool {
    use crate::generated::AnnotationSidebarCommand;
    match command {
        AnnotationSidebarCommand::Assist => state.editor.assistavailable,
        AnnotationSidebarCommand::Delete | AnnotationSidebarCommand::Duplicate => state
            .editor
            .selectedobject
            .is_some_and(|index| state.scene.objects.get(usize::from(index)).is_some()),
        AnnotationSidebarCommand::Undo => state.canundo,
        AnnotationSidebarCommand::Redo => state.canredo,
        AnnotationSidebarCommand::RedrawBox => {
            selected_shape(state, AnnotationShape::Box)
                && state.editor.tool != crate::generated::AnnotationTool::Box
        }
        AnnotationSidebarCommand::SplineInsertKnot
        | AnnotationSidebarCommand::SplineClose
        | AnnotationSidebarCommand::SplineReopen => selected_shape(state, AnnotationShape::Spline),
        AnnotationSidebarCommand::SplineDeleteKnot => {
            selected_shape(state, AnnotationShape::Spline)
                && state.editor.selectedsplinesegment.is_some()
        }
        AnnotationSidebarCommand::SkeletonSkip
        | AnnotationSidebarCommand::SkeletonHide
        | AnnotationSidebarCommand::SkeletonShow
        | AnnotationSidebarCommand::SkeletonOccluded
        | AnnotationSidebarCommand::SkeletonReseed => {
            selected_shape(state, AnnotationShape::Skeleton)
        }
    }
}
