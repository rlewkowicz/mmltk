use super::sidebar::{ColorRangeDraft, Component, Message, swatch};
use crate::fluent_theme::Element;
use crate::generated::{
    self, AnnotationColorChannel, AnnotationColorRangeMember, AnnotationHandleRole,
    AnnotationObject, AnnotationShape, AnnotationSidebarCommand, AnnotationUiState,
};
use crate::studio::annotation_properties::{self as site, Action};
use crate::view::shared::Choices;
use crate::view_model::AnnotationModel;

/// Borrowed inspector state for a single annotation page render.
pub(crate) struct AnnotationProperties<'a> {
    /// Current document and editor facts when installed.
    pub(crate) snapshot: Option<&'a generated::AnnotationSnapshot>,
    /// Drawable class color for the selected object or category.
    pub(crate) active: Option<Category<'a>>,
    /// Catalog and scene totals derived from the current snapshot.
    pub(crate) classes: Option<Classes<'a>>,
    /// A valid scene object is selected.
    pub(crate) selected: bool,
    /// Pending enabled state for the selected object.
    pub(crate) selected_enabled: bool,
    /// Proposed class name borrowed from the inspector.
    pub(crate) category: &'a str,
    /// Document edits may currently be submitted.
    pub(crate) available: bool,
    /// Route inspector text focus changes to the editor.
    pub(crate) focused: bool,
    /// Expose cancellation of an active operation.
    pub(crate) stop: bool,
    /// Allow class creation with a nonempty editable draft.
    pub(crate) add: bool,
    /// Allow removing all objects from a nonempty editable scene.
    pub(crate) clear: bool,
    /// Handle controls available for a selected spline.
    pub(crate) spline: Option<Spline<'a>>,
    /// Joint controls available for a selected skeleton.
    pub(crate) skeleton: Option<Skeleton<'a>>,
    /// Color and cleanup controls for a selected mask.
    pub(crate) mask: Option<Mask<'a>>,
    /// Permit submission when editing is available and a handle exists.
    pub(crate) apply_handle: bool,
    /// Allow applying color drafts while edits are available.
    pub(crate) apply_colors: bool,
}

impl crate::studio::Page for AnnotationProperties<'_> {
    /// Associate the property template with the annotation workflow.
    const FEATURE: generated::FeatureId = generated::FeatureId::Annotate;
}

/// Catalog projection sharing the editor’s selection and command state.
pub(crate) struct Classes<'a> {
    /// Scene and editor borrowed for category rendering.
    state: &'a AnnotationUiState,
    /// Zero-based editor category, absent without a selection.
    pub(crate) selected: Option<u16>,
    /// Number of classes in the scene catalog.
    pub(crate) count: usize,
    /// Scene object count used to enable clearing.
    pub(crate) objects: usize,
    /// Actions applicable to the current editor selection.
    pub(crate) commands: Commands<'a>,
}

/// One catalog entry with its preview and selection state.
pub(crate) struct Category<'a> {
    /// Zero-based class index submitted on selection.
    pub(crate) index: u16,
    /// Display name borrowed from the scene catalog.
    pub(crate) name: &'a str,
    /// Optional display color resolved for this class.
    pub(crate) swatch: Option<iced::Color>,
    /// This entry matches the editor’s selected category.
    pub(crate) selected: bool,
}

impl<'a> Classes<'a> {
    /// Collect counts, selection and commands from one UI snapshot.
    fn new(state: &'a AnnotationUiState) -> Self {
        Self {
            state,
            selected: state.editor.selectedcategory,
            count: state.scene.categories.len(),
            objects: state.scene.objects.len(),
            commands: Commands(state),
        }
    }

    /// Pair a catalog name with its index, swatch and selection flag.
    fn category(&self, index: usize, name: &'a str) -> Category<'a> {
        Category {
            index: index as u16,
            name,
            swatch: swatch(self.state, index),
            selected: self.selected == Some(index as u16),
        }
    }

    /// Prefer the selected object’s category and omit entries lacking a swatch.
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

    /// Yield class rows in their original catalog order.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Category<'a>> {
        self.state
            .scene
            .categories
            .iter()
            .enumerate()
            .map(|(index, name)| self.category(index, &name.value))
    }
}

/// Filters available operations for the properties panel.
pub(crate) struct Commands<'a>(
    /// Borrow editor facts throughout command enumeration.
    &'a AnnotationUiState,
);

impl Commands<'_> {
    /// Yield eligible sidebar commands except separately rendered undo and redo.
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

/// Knot selection and coordinate drafts for a selected spline.
pub(crate) struct Spline<'a> {
    /// Scene object supplying knot order for the picker.
    object: &'a AnnotationObject,
    /// Handle roles with the pointer target selected when available.
    pub(crate) roles: Choices<AnnotationHandleRole>,
    /// Spline modes with the draft mode selected.
    pub(crate) modes: Choices<generated::AnnotationSplineHandleMode>,
    /// A selected segment and valid handle target admit editing.
    pub(crate) editable: bool,
    /// Unparsed horizontal handle coordinate borrowed from the inspector.
    pub(crate) x: &'a str,
    /// Unparsed vertical handle coordinate borrowed from the inspector.
    pub(crate) y: &'a str,
}

impl Spline<'_> {
    /// Yield zero-based knot indices in document order.
    pub(crate) fn iter(&self) -> impl Iterator<Item = u16> {
        self.object
            .splineknots
            .iter()
            .enumerate()
            .map(|(index, _)| index as u16)
    }
}

/// Joint list and potential connections for a selected skeleton.
pub(crate) struct Skeleton<'a> {
    /// Borrowed shape supplying nodes and existing edges.
    object: &'a AnnotationObject,
    /// First endpoint for connection controls when a joint is selected.
    selected: Option<u16>,
}

/// Skeleton node paired with its index and optional edge action.
pub(crate) struct Joint<'a> {
    /// Borrow the node from the selected document object.
    pub(crate) node: &'a generated::AnnotationSkeletonNode,
    /// Zero-based joint position in the skeleton.
    pub(crate) index: u16,
    /// Edge state when a different joint is selected.
    pub(crate) connection: Option<Connection>,
}

/// Proposed edge from the selected joint to this row.
pub(crate) struct Connection {
    /// Index of the selected joint serving as the other endpoint.
    pub(crate) first: u16,
    /// An edge already exists in either direction.
    pub(crate) connected: bool,
}

impl<'a> Skeleton<'a> {
    /// Yield joints in order and check edges to the distinct selected endpoint.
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

/// Mask editing choices and borrowed color range drafts.
pub(crate) struct Mask<'a> {
    /// Indicates whether color sampling is active.
    pub(crate) sampling: bool,
    /// Generated cleanup operations available to the mask editor.
    pub(crate) cleanup: &'static [generated::AnnotationMaskCleanup],
    /// Declared channel order shared by both color ranges.
    pub(crate) channels: &'static [AnnotationColorChannel],
    /// Inspector owning temporary text for each range member.
    draft: &'a Component,
}

/// One supported or unsupported mask color range.
pub(crate) struct Range<'a> {
    /// Select the supported color range when true.
    pub(crate) supported: bool,
    /// A draft exists for this side of the mask.
    pub(crate) present: bool,
    /// Borrowed channel text when a range has been prepared.
    draft: Option<&'a ColorRangeDraft>,
}

/// One range member expanded into per-channel inputs.
pub(crate) struct ChannelRow<'a> {
    /// Declared color range member edited by this row.
    pub(crate) member: AnnotationColorRangeMember,
    /// Borrow the range owning this row’s channel values.
    draft: &'a ColorRangeDraft,
}

/// Single editable component of a mask color.
pub(crate) struct Channel<'a> {
    /// Channel addressed when forwarding a text change.
    pub(crate) kind: AnnotationColorChannel,
    /// Current component text before parsing and validation.
    pub(crate) value: &'a str,
}

impl<'a> Mask<'a> {
    /// Yield the supported range first and the unsupported range second.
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
    /// Enumerate declared range members only when a draft exists.
    pub(crate) fn iter(&self) -> impl Iterator<Item = ChannelRow<'a>> {
        self.draft.into_iter().flat_map(|draft| {
            AnnotationColorRangeMember::ALL
                .iter()
                .map(move |&member| ChannelRow { member, draft })
        })
    }
}

impl<'a> ChannelRow<'a> {
    /// Pair each declared channel with its borrowed member text.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Channel<'a>> {
        AnnotationColorChannel::ALL.iter().map(|&kind| Channel {
            kind,
            value: self.draft.text(self.member, kind),
        })
    }
}

/// Build shape-specific controls and map Studio actions to inspector messages.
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

/// Match a requested shape against the selected object if still present.
fn selected_shape(state: &crate::generated::AnnotationUiState, shape: AnnotationShape) -> bool {
    state
        .editor
        .selectedobject
        .and_then(|index| state.scene.objects.get(usize::from(index)))
        .is_some_and(|object| object.shape == shape)
}

/// Check command eligibility against shape, tool, selection and undo history.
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
