use super::sidebar::{ColorRangeDraft, Component, Message, class_label};
use crate::fluent_theme::Element;
use crate::generated::{
    AnnotationColorChannel, AnnotationColorRangeMember, AnnotationHandleRole, AnnotationShape,
    AnnotationSplineHandleMode,
};
use crate::view::shared::controls::button;
use crate::view::shared::{
    card,
    controls::{action_cell, grid, selected_cell, toggle_cell},
    status_text,
};
use iced::Fill;
use iced::widget::{column, container, row, text, text_input};

pub(super) fn view<'a>(
    inspector: &'a Component,
    model: &'a crate::view_model::AnnotationModel,
    available: bool,
    stop_available: bool,
) -> Element<'a, Message> {
    let ui = model.snapshot.as_ref().map(|snapshot| &snapshot.ui);
    let active_class: Element<'a, Message> = ui
        .and_then(|state| {
            let index = state
                .editor
                .selectedobject
                .and_then(|index| {
                    state
                        .scene
                        .objects
                        .get(index as usize)
                        .map(|object| object.category)
                })
                .or(state.editor.selectedcategory)? as usize;
            let name = &state.scene.categories.get(index)?.value;
            let color =
                crate::presentation_surface::labels::class_color(state.scene.palette.get(index)?);
            Some(
                iced::widget::row![
                    container(iced::widget::space::horizontal())
                        .width(16)
                        .height(16)
                        .style(move |_| iced::widget::container::Style {
                            background: Some(color.into()),
                            ..Default::default()
                        })
                        .id("annotation.class.active.swatch"),
                    text(name).width(Fill)
                ]
                .spacing(8)
                .into(),
            )
        })
        .unwrap_or_else(|| text("Select a class to draw").into());
    let sidebar = crate::generated::ANNOTATION_SIDEBAR_COMMAND_VALUES
        .iter()
        .copied()
        .filter(|command| {
            !matches!(
                command,
                crate::generated::AnnotationSidebarCommand::Undo
                    | crate::generated::AnnotationSidebarCommand::Redo
            )
        })
        .filter(|command| ui.is_some_and(|state| sidebar_available(state, *command)))
        .fold(grid(108.0, 2), |row, command| {
            row.push(
                action_cell(
                    text(command_label(command)),
                    ui.is_some_and(|state| available && sidebar_available(state, command))
                        .then_some(Message::Sidebar(command)),
                )
                .id(format!("annotation.command.{command:?}")),
            )
        });
    let properties = ui.map(|state| {
        let selected_object = inspector.selected_object(model).map(|(_, object)| object);
        let selected_spline = inspector.selected_shape(model, AnnotationShape::Spline);
        let selected_mask = inspector.selected_shape(model, AnnotationShape::Mask);
        let selected_skeleton = inspector.selected_shape(model, AnnotationShape::Skeleton);
        let categories = state.scene.categories.iter().enumerate().fold(
            grid(104.0, 2),
            |list, (index, name)| {
                list.push(selected_cell(
                    format!("annotation.class.{index}"),
                    class_label(state, index, name.value.clone()),
                    state.editor.selectedcategory == Some(index as u16),
                    available.then_some(Message::ClassSelected(index as u16)),
                ))
            },
        );
        let reclassify = action_cell(
            "Apply class and visibility",
            state
                .editor
                .selectedcategory
                .filter(|_| available && selected_object.is_some())
                .map(Message::SelectedObjectApplied),
        );
        let spline_segments = selected_spline.map_or_else(
            || column![].spacing(4),
            |object| {
                object.splineknots.iter().enumerate().fold(
                    column![].spacing(4),
                    |row, (index, _)| {
                        row.push(
                            action_cell(
                                text(format!("Knot {index}")),
                                available.then_some(Message::SplineSelected(index as u16)),
                            )
                            .id(format!("annotation.knot.{index}")),
                        )
                    },
                )
            },
        );
        let handle_roles = crate::generated::ANNOTATION_HANDLE_ROLE_VALUES
            .iter()
            .copied()
            .filter(|role| {
                matches!(
                    role,
                    AnnotationHandleRole::SplineInHandle | AnnotationHandleRole::SplineOutHandle
                )
            })
            .fold(grid(102.0, 2), |row, role| {
                row.push(selected_cell(
                    format!("annotation.handle.{role:?}"),
                    text(handle_label(role)),
                    inspector.pointer_target(model).role == Some(role),
                    available.then_some(Message::HandleSelected(role)),
                ))
            });
        let handle_modes = crate::generated::ANNOTATION_SPLINE_HANDLE_MODE_VALUES
            .iter()
            .copied()
            .fold(grid(100.0, 2), |row, mode| {
                row.push(selected_cell(
                    format!("annotation.handle.mode.{mode:?}"),
                    text(mode_label(mode)),
                    inspector.handle_mode == mode,
                    (available
                        && selected_spline.is_some()
                        && inspector.selected_spline_segment(model).is_some()
                        && inspector.handle_target_available(model))
                    .then_some(Message::HandleModeChanged(mode)),
                ))
            });
        let skeleton_nodes = selected_skeleton.map_or_else(
            || column![].spacing(4),
            |object| {
                object.skeletonnodes.iter().enumerate().fold(
                    column![].spacing(4),
                    |row, (index, node)| {
                        let mut controls = grid(90.0, 2).push(
                            button(text(format!("{} · {:?}", node.key, node.visibility)))
                                .id(format!("annotation.joint.{index}"))
                                .focusable()
                                .width(Fill)
                                .on_press_maybe(
                                    available.then_some(Message::SkeletonSelected(index as u16)),
                                ),
                        );
                        if let Some(first) = state
                            .editor
                            .selectedskeletonjoint
                            .filter(|first| *first as usize != index)
                        {
                            let second = index as u16;
                            let connected = object.skeletonedges.iter().any(|edge| {
                                (edge.source == first && edge.target == second)
                                    || (edge.target == first && edge.source == second)
                            });
                            controls = controls.push(
                                button(if connected { "Disconnect" } else { "Connect" })
                                    .id(format!("annotation.connection.{first}.{second}"))
                                    .focusable()
                                    .width(Fill)
                                    .on_press_maybe(available.then_some(
                                        Message::SkeletonConnection {
                                            first,
                                            second,
                                            connected: !connected,
                                        },
                                    )),
                            );
                        }
                        row.push(controls)
                    },
                )
            },
        );
        let cleanup = crate::generated::ANNOTATION_MASK_CLEANUP_VALUES
            .iter()
            .copied()
            .fold(grid(102.0, 2), |row, operation| {
                row.push(action_cell(
                    text(cleanup_label(operation)),
                    (available && selected_mask.is_some())
                        .then_some(Message::MaskCleanup(operation)),
                ))
            });
        column![
            text("Class for new objects").size(12),
            iced::widget::scrollable(container(categories).padding(iced::Padding::ZERO.bottom(1)))
                .id(super::CLASS_LIST_ID)
                .height(iced::Length::Shrink.max(super::LIST_MAX_HEIGHT))
                .width(Fill),
            row![
                text_input("New category", &inspector.category_draft)
                    .on_focus(Message::TextFocused)
                    .on_input(Message::CategoryDraftChanged),
                iced::widget::button("Add").focusable().on_press_maybe(
                    (available && !inspector.category_draft.is_empty())
                        .then_some(Message::CategoryApplied)
                )
            ]
            .spacing(4),
            selected_object.map(|_| column![
                toggle_cell(
                    "Selected object enabled",
                    inspector.selected_enabled,
                    true,
                    Message::SelectedObjectEnabled
                ),
                reclassify.id("annotation.properties.apply"),
            ]
            .spacing(4)),
            sidebar,
            selected_spline.map(|_| column![
                text("Spline knots and handles"),
                spline_segments,
                handle_roles,
                handle_modes,
                row![
                    column![
                        text("X").size(12),
                        text_input("Handle x", &inspector.handle_x_draft)
                            .on_focus(Message::TextFocused)
                            .on_input(Message::HandleXChanged)
                    ],
                    column![
                        text("Y").size(12),
                        text_input("Handle y", &inspector.handle_y_draft)
                            .on_focus(Message::TextFocused)
                            .on_input(Message::HandleYChanged)
                    ]
                ]
                .spacing(4),
                action_cell(
                    "Apply handle",
                    (available && inspector.handle_target_available(model))
                        .then_some(Message::HandleApplied)
                )
            ]
            .spacing(4)),
            selected_skeleton.map(|_| column![text("Skeleton joints"), skeleton_nodes].spacing(4)),
            selected_mask.map(|_| column![
                crate::view::shared::card_section(
                    "Mask",
                    crate::view::shared::CardHeading::H3,
                    cleanup
                ),
                crate::view::shared::card_section(
                    "Color",
                    crate::view::shared::CardHeading::H3,
                    column![
                        toggle_cell(
                            "Sample mask colors",
                            inspector.mask_sampling(),
                            true,
                            Message::MaskSamplingChanged
                        ),
                        color_range_controls(inspector.mask_sup_draft.as_ref(), true),
                        color_range_controls(inspector.mask_nosup_draft.as_ref(), false),
                        action_cell(
                            "Apply mask colors",
                            available.then_some(Message::MaskColorsRequested)
                        )
                    ]
                    .spacing(5)
                )
            ]
            .spacing(5)),
            action_cell(
                "Clear scene objects",
                (available && !state.scene.objects.is_empty())
                    .then_some(Message::SceneResetRequested)
            )
            .id("annotation.scene.clear"),
        ]
        .spacing(6)
    });
    container(card(
        "Object",
        "",
        column![
            active_class,
            status_text(ui.map_or_else(
                || "No document open".into(),
                |state| format!(
                    "{} objects · {} classes · revision {}",
                    state.scene.objects.len(),
                    state.scene.categories.len(),
                    state.documentrevision
                )
            )),
            container(
                text(
                    model
                        .snapshot
                        .as_ref()
                        .map_or("Operation unavailable", |snapshot| {
                            if snapshot.cancellationrequested {
                                "Stopping"
                            } else if snapshot.busy {
                                "Active"
                            } else if snapshot.ui.documentrevision != snapshot.ui.savedrevision {
                                "Unsaved changes"
                            } else {
                                "All changes saved"
                            }
                        })
                )
                .size(12)
            )
            .id("annotation.operation"),
            properties,
            action_cell("Stop", stop_available.then_some(Message::StopRequested))
                .id("annotation.stop")
        ]
        .spacing(6),
    ))
    .id(super::SIDEBAR_ID)
    .into()
}
fn color_range_controls(draft: Option<&ColorRangeDraft>, supported: bool) -> Element<'_, Message> {
    let Some(draft) = draft else {
        return column![].into();
    };
    let (title, range_id) = if supported {
        ("Supported range", "sup")
    } else {
        ("Unsupported range", "nosup")
    };
    let labels = |channel| match channel {
        AnnotationColorChannel::Hue => ("Hue", "hue"),
        AnnotationColorChannel::Saturation => ("Sat.", "saturation"),
        AnnotationColorChannel::Value => ("Value", "value"),
    };
    let mut header = row![iced::widget::space().width(40)].spacing(4);
    for &channel in AnnotationColorChannel::ALL {
        header = header.push(text(labels(channel).0).size(12).width(Fill));
    }
    let mut controls = column![text(title), header].spacing(3);
    for &member in AnnotationColorRangeMember::ALL {
        let label = match member {
            AnnotationColorRangeMember::Center => "Center",
            AnnotationColorRangeMember::Minus => "Minus",
            AnnotationColorRangeMember::Plus => "Plus",
        };
        let mut fields = row![text(label).size(12).width(40)].spacing(4);
        for &channel in AnnotationColorChannel::ALL {
            fields = fields.push(
                text_input(labels(channel).1, draft.text(member, channel))
                    .id(format!("annotation.mask.{range_id}.{member:?}.{channel:?}"))
                    .on_focus(Message::TextFocused)
                    .on_input(move |value| Message::MaskChannelChanged {
                        supported,
                        member,
                        channel,
                        value,
                    }),
            );
        }
        controls = controls.push(fields);
    }
    controls.into()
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

fn command_label(command: crate::generated::AnnotationSidebarCommand) -> &'static str {
    use crate::generated::AnnotationSidebarCommand::*;
    match command {
        Assist => "Run assistance",
        Delete => "Delete selected object",
        Duplicate => "Duplicate selected object",
        Undo => "Undo",
        Redo => "Redo",
        RedrawBox => "Redraw rectangle",
        SplineInsertKnot => "Insert spline knot",
        SplineClose => "Close spline",
        SplineReopen => "Open spline",
        SplineDeleteKnot => "Delete selected knot",
        SkeletonSkip => "Select next joint",
        SkeletonHide => "Unannotated",
        SkeletonShow => "Visible",
        SkeletonOccluded => "Occluded",
        SkeletonReseed => "Reset selected joint",
    }
}
fn handle_label(role: AnnotationHandleRole) -> &'static str {
    match role {
        AnnotationHandleRole::Point => "Point",
        AnnotationHandleRole::SplineKnot => "Knot",
        AnnotationHandleRole::SplineInHandle => "Incoming handle",
        AnnotationHandleRole::SplineOutHandle => "Outgoing handle",
        AnnotationHandleRole::SkeletonNode => "Joint",
        AnnotationHandleRole::BoxCorner => "Rectangle corner",
    }
}
fn mode_label(mode: AnnotationSplineHandleMode) -> &'static str {
    match mode {
        AnnotationSplineHandleMode::Corner => "Independent handles",
        AnnotationSplineHandleMode::Smooth => "Smooth tangent",
        AnnotationSplineHandleMode::Mirrored => "Mirrored handles",
    }
}
fn cleanup_label(operation: crate::generated::AnnotationMaskCleanup) -> &'static str {
    use crate::generated::AnnotationMaskCleanup::*;
    match operation {
        LargestComponent => "Keep largest region",
        FillHoles => "Fill enclosed holes",
        Dilate => "Expand mask",
        Erode => "Shrink mask",
        Open => "Remove small protrusions",
        Close => "Close small gaps",
    }
}
