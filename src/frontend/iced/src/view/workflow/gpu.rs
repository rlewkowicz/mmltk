use crate::fluent_theme::Element;
use crate::generated::{self, FeatureId};
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view_model::ApplicationModel;
use crate::view_model::selected_gpu_ordinals;
use iced::widget::{checkbox, column, container, text};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Message {
    Device(i32),
    Paired(bool),
    Transport(generated::TrainingTransport),
    Precision(generated::ComputePrecision),
    Ignore,
}

pub fn update(
    feature: FeatureId,
    settings: &mut SettingsModel,
    message: Message,
) -> Result<EditSchedule, String> {
    let device = match message {
        Message::Device(device) => device,
        Message::Paired(paired) => {
            let request = &settings
                .draft
                .as_ref()
                .ok_or("Settings unavailable")?
                .workflows
                .train
                .request;
            let workers = generated::training_worker_devices(&request.deviceids, paired);
            let transport =
                generated::training_transport(request.transport, request.deviceids.len(), paired);
            return settings.edit_group(EditCadence::Immediate, |draft| {
                [
                    generated::edit_workflowstrainrequestworkerdevices(draft, workers),
                    generated::edit_workflowstrainrequesttransport(draft, transport),
                ]
            });
        }
        Message::Transport(transport) => {
            return settings.edit(EditCadence::Immediate, |draft| {
                generated::edit_workflowstrainrequesttransport(draft, transport)
            });
        }
        Message::Precision(precision) => {
            return settings.edit(EditCadence::Immediate, |draft| match feature {
                FeatureId::Train => {
                    generated::edit_workflowstrainrequestprecision(draft, precision)
                }
                FeatureId::Validate => {
                    generated::edit_workflowsvalidaterequestprecision(draft, precision)
                }
                FeatureId::Predict => {
                    generated::edit_workflowspredictrequestprecision(draft, precision)
                }
                _ => unreachable!(),
            });
        }
        Message::Ignore => unreachable!("disabled GPU controls are ignored by the workflow"),
    };
    if device < 0 {
        return Err("CUDA device ID must be nonnegative".into());
    }
    if feature == FeatureId::Train {
        let request = &settings
            .draft
            .as_ref()
            .ok_or("Settings are unavailable")?
            .workflows
            .train
            .request;
        let mut devices = request.deviceids.clone();
        let mut nodes: Vec<_> = devices
            .iter()
            .enumerate()
            .map(|(rank, _)| {
                request
                    .numanodes
                    .get(rank)
                    .copied()
                    .unwrap_or(if devices.len() == 1 {
                        request.numanode
                    } else {
                        -1
                    })
            })
            .collect();
        if let Some(rank) = devices.iter().position(|value| *value == device) {
            if devices.len() == 1 {
                return Err("Select at least one training GPU".into());
            }
            devices.remove(rank);
            nodes.remove(rank);
        } else {
            let constraint = generated::constraint_workflowstrainrequestdeviceids();
            if devices.len() >= constraint.maximum_items {
                return Err("Training GPU selection exceeds capacity".into());
            }
            devices.push(device);
            nodes.push(-1);
        }
        let workers =
            generated::training_worker_devices(&devices, !request.workerdevices.is_empty());
        let transport =
            generated::training_transport(request.transport, devices.len(), !workers.is_empty());
        return settings.edit_group(EditCadence::Immediate, |draft| {
            [
                generated::edit_workflowstrainrequestdeviceids(draft, devices),
                generated::edit_workflowstrainrequestnumanodes(draft, nodes),
                generated::edit_workflowstrainrequestnumanode(draft, -1),
                generated::edit_workflowstrainrequestworkerdevices(draft, workers),
                generated::edit_workflowstrainrequesttransport(draft, transport),
            ]
        });
    }
    settings.edit(EditCadence::Immediate, |draft| match feature {
        FeatureId::Validate => generated::edit_workflowsvalidaterequestdeviceid(draft, device),
        FeatureId::Predict => generated::edit_workflowspredictrequestdeviceid(draft, device),
        FeatureId::Export => generated::edit_workflowsexportstatedeviceid(draft, device),
        FeatureId::Live => generated::edit_workflowsliverequestdeviceid(draft, device),
        _ => unreachable!(),
    })
}

pub fn view<'a>(
    feature: FeatureId,
    model: &'a ApplicationModel,
    settings: &'a SettingsModel,
) -> Element<'a, Message> {
    let name = match feature {
        FeatureId::Train => "train",
        FeatureId::Validate => "validate",
        FeatureId::Predict => "predict",
        FeatureId::Export => "export",
        FeatureId::Live => "live",
        _ => unreachable!(),
    };
    let selection = settings
        .draft
        .as_ref()
        .map(|state| selected_gpu_ordinals(feature, state))
        .unwrap_or_default();
    let inventory = model
        .settings_snapshot
        .as_ref()
        .map(|state| state.cudadevices.as_slice())
        .unwrap_or_default();
    let enabled = model.settings_edit_available()
        && !model.primary_action_active(feature)
        && !(feature == FeatureId::Train && settings.training_membership_pending());
    let mut content = column![].spacing(super::FIELD_SPACING);
    if inventory.is_empty() {
        content = content.push(text("No CUDA GPUs available"));
    }
    for device in inventory {
        let chosen = selection.contains(&device.ordinal);
        let editable =
            enabled && !(chosen && (feature != FeatureId::Train || selection.len() == 1));
        let label = format!(
            "GPU {} · {} · {:.2} GiB",
            device.ordinal,
            device.name,
            device.totalvram as f64 / 1_073_741_824.0
        );
        content = content.push(
            checkbox(chosen)
                .focusable()
                .id(format!("{name}.gpu.device.{}", device.ordinal))
                .label(label)
                .on_toggle_maybe(editable.then_some(move |_| Message::Device(device.ordinal))),
        );
    }
    for device in selection {
        if inventory.iter().all(|fact| fact.ordinal != *device) {
            let ordinal = *device;
            content = content.push(
                checkbox(true)
                    .focusable()
                    .id(format!("{name}.gpu.device.{ordinal}"))
                    .label(format!("GPU {ordinal} · unavailable"))
                    .on_toggle_maybe(
                        (enabled && feature == FeatureId::Train && selection.len() > 1)
                            .then_some(move |_| Message::Device(ordinal)),
                    ),
            );
        }
    }
    if let Some(draft) = settings
        .draft
        .as_ref()
        .filter(|_| feature == FeatureId::Train)
    {
        let request = &draft.workflows.train.request;
        let paired = !request.workerdevices.is_empty();
        if generated::training_pair_available(selection.len()) {
            content = content.push(
                checkbox(paired)
                    .focusable()
                    .id("train.gpu.paired")
                    .label("Two workers per GPU")
                    .on_toggle_maybe(enabled.then_some(Message::Paired)),
            );
        }
        if generated::training_pair_available(selection.len()) {
            let active = generated::training_transport(request.transport, selection.len(), paired);
            for &transport in generated::TRAINING_TRANSPORT_VALUES.iter() {
                if generated::training_transport(transport, selection.len(), paired) != transport {
                    continue;
                }
                let label = match transport {
                    generated::TrainingTransport::Ordinary => "Ordinary",
                    generated::TrainingTransport::CudaStore => "CUDA writes",
                    generated::TrainingTransport::VulkanTransfer => "Vulkan transfers",
                    generated::TrainingTransport::NativeMultiRank => {
                        "Native multi-rank (experimental)"
                    }
                };
                content = content.push(
                    checkbox(active == transport)
                        .focusable()
                        .id(format!("train.gpu.transport.{transport:?}"))
                        .label(label)
                        .on_toggle_maybe(
                            (enabled && active != transport)
                                .then_some(move |_| Message::Transport(transport)),
                        ),
                );
            }
        }
        let ranks = if paired {
            request.workerdevices.as_slice()
        } else {
            selection
        };
        content = content.push(
            text(format!(
                "Rank order: {}",
                ranks
                    .iter()
                    .map(i32::to_string)
                    .collect::<Vec<_>>()
                    .join(", ")
            ))
            .size(12),
        );
    }
    if let Some(draft) = settings.draft.as_ref() {
        let (selected, native) = match feature {
            FeatureId::Train => (Some(draft.workflows.train.request.precision), true),
            FeatureId::Validate => (
                Some(draft.workflows.validate.request.precision),
                draft.workflows.validate.modelinput == generated::ModelArtifactInputKind::Weights,
            ),
            FeatureId::Predict => (
                Some(draft.workflows.predict.request.precision),
                draft.workflows.predict.modelinput == generated::ModelArtifactInputKind::Weights,
            ),
            _ => (None, false),
        };
        if let Some(selected) = selected {
            content = content.push(text("Precision").size(14));
            let editable = enabled && native;
            let mut choices = crate::view::shared::controls::grid(104.0, 3);
            for precision in generated::COMPUTE_PRECISION_VALUES.iter().copied() {
                let (suffix, label) = match precision {
                    generated::ComputePrecision::Float32 => ("fp32", "FP32"),
                    generated::ComputePrecision::Float16 => ("fp16", "AMP FP16"),
                    generated::ComputePrecision::BFloat16 => ("bf16", "AMP BF16"),
                };
                choices = choices.push(crate::view::shared::controls::radio_choice(
                    format!("{name}.precision.{suffix}"),
                    label,
                    selected == precision,
                    editable.then_some(Message::Precision(precision)),
                    Message::Ignore,
                ));
            }
            content = content.push(choices);
            if !native {
                content = content.push(text("ONNX and TensorRT use the precision stored in the model. These choices apply to native weights.").size(12));
            } else if feature == FeatureId::Train {
                content =
                    content.push(text("Training validation uses the same precision.").size(12));
            }
        }
    }
    container(crate::view::shared::card("GPU", "", content))
        .id(format!("{name}.card.gpu"))
        .width(iced::Fill)
        .into()
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn precision_edits_follow_the_workflow_and_preserve_device_selection() {
        let mut settings = crate::view::settings::installed_settings_model();
        for feature in [FeatureId::Train, FeatureId::Validate, FeatureId::Predict] {
            let devices = selected_gpu_ordinals(feature, settings.draft.as_ref().unwrap()).to_vec();
            for precision in generated::COMPUTE_PRECISION_VALUES.iter().copied() {
                update(feature, &mut settings, Message::Precision(precision)).unwrap();
                let draft = settings.draft.as_ref().unwrap();
                let selected = match feature {
                    FeatureId::Train => draft.workflows.train.request.precision,
                    FeatureId::Validate => draft.workflows.validate.request.precision,
                    FeatureId::Predict => draft.workflows.predict.request.precision,
                    _ => unreachable!(),
                };
                assert_eq!(selected, precision);
                assert_eq!(selected_gpu_ordinals(feature, draft), devices);
            }
        }
    }
    #[test]
    fn selections_preserve_drafts_rank_order_and_locality() {
        let mut settings = crate::view::settings::installed_settings_model();
        settings
            .edit(EditCadence::Debounced, |draft| {
                generated::edit_workflowstrainrequestbatchsize(draft, 2)
            })
            .unwrap();
        let train = &mut settings.draft.as_mut().unwrap().workflows.train.request;
        train.deviceids = vec![3];
        train.numanode = 2;
        update(FeatureId::Train, &mut settings, Message::Device(7)).unwrap();
        update(FeatureId::Train, &mut settings, Message::Device(1)).unwrap();
        update(FeatureId::Train, &mut settings, Message::Device(7)).unwrap();
        let train = &settings.draft.as_ref().unwrap().workflows.train.request;
        assert_eq!(train.deviceids, vec![3, 1]);
        assert_eq!(train.numanodes, vec![2, -1]);
        assert_eq!(train.numanode, -1);
        assert_eq!(train.batchsize, 2);
        for feature in [
            FeatureId::Validate,
            FeatureId::Predict,
            FeatureId::Export,
            FeatureId::Live,
        ] {
            update(feature, &mut settings, Message::Device(5)).unwrap();
            assert_eq!(
                selected_gpu_ordinals(feature, settings.draft.as_ref().unwrap()),
                vec![5]
            );
        }
        update(FeatureId::Train, &mut settings, Message::Device(1)).unwrap();
        assert!(update(FeatureId::Train, &mut settings, Message::Device(3)).is_err());
        assert_eq!(
            settings
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .numanodes,
            vec![2]
        );
        assert!(settings.has_local_edits());
    }
    #[test]
    fn cards_keep_native_device_identity_and_disable_active_run_edits() {
        use iced::advanced::{Layout, Shell, layout, renderer::Headless, widget};
        use iced::{Event, Point, Rectangle, Size, mouse, window};
        let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("GPU cards require the container renderer");
        struct Target {
            id: widget::Id,
            bounds: Option<Rectangle>,
            focus_bounds: Option<Rectangle>,
        }
        impl widget::Operation for Target {
            fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
                operate(self);
            }
            fn focusable(
                &mut self,
                id: Option<&widget::Id>,
                bounds: Rectangle,
                _: &mut dyn widget::operation::Focusable,
            ) {
                if id == Some(&self.id) {
                    self.focus_bounds = Some(bounds);
                }
            }
            fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
                if id == Some(&self.id) {
                    self.bounds = Some(bounds);
                }
            }
        }
        for (feature, name) in [
            (FeatureId::Train, "train"),
            (FeatureId::Validate, "validate"),
            (FeatureId::Predict, "predict"),
            (FeatureId::Export, "export"),
            (FeatureId::Live, "live"),
        ] {
            for active in [false, true] {
                for width in [160.0, 360.0] {
                    let mut model = crate::view_model::test_support::bootstrapped();
                    model.settings_snapshot.as_mut().unwrap().cudadevices = vec![
                        generated::CudaDeviceFact {
                            ordinal: 0,
                            name: "First GPU".into(),
                            totalvram: 12 << 30,
                        },
                        generated::CudaDeviceFact {
                            ordinal: 1,
                            name: "Second GPU".into(),
                            totalvram: 24 << 30,
                        },
                    ];
                    match feature {
                        FeatureId::Train => {
                            model.workflow.training.as_mut().unwrap().local.active = active
                        }
                        FeatureId::Validate => {
                            model.workflow.validation.as_mut().unwrap().operation.active = active
                        }
                        FeatureId::Predict => {
                            model.predict_snapshot.as_mut().unwrap().operation.active = active
                        }
                        FeatureId::Live => model.live_snapshot.as_mut().unwrap().running = active,
                        FeatureId::Export => {
                            model.workflow.export.as_mut().unwrap().active = active
                        }
                        _ => unreachable!(),
                    }
                    let mut settings = crate::view::settings::installed_settings_model();
                    // Exercise weights and compiled-artifact policy at the two actual card widths.
                    let format = if width > 200.0 {
                        generated::ModelArtifactInputKind::Weights
                    } else {
                        generated::ModelArtifactInputKind::Onnx
                    };
                    let workflows = &mut settings.draft.as_mut().unwrap().workflows;
                    workflows.validate.modelinput = format;
                    workflows.predict.modelinput = format;
                    let mut element = view(feature, &model, &settings);
                    let mut tree = widget::Tree::new(&element);
                    tree.diff(&mut element);
                    let viewport = Rectangle::new(Point::ORIGIN, Size::new(width, 1000.0));
                    let node = element.as_widget_mut().layout(
                        &mut tree,
                        &renderer,
                        &layout::Limits::new(Size::ZERO, viewport.size()),
                    );
                    let mut target = Target {
                        id: widget::Id::from(format!("{name}.gpu.device.1")),
                        bounds: None,
                        focus_bounds: None,
                    };
                    element.as_widget_mut().operate(
                        &mut tree,
                        Layout::new(&node),
                        &renderer,
                        &mut target,
                    );
                    let bounds = target
                        .bounds
                        .expect("native ordinal retains its stable widget identity");
                    assert!(bounds.width <= width);
                    assert_eq!(target.focus_bounds, (!active).then_some(bounds));
                    let cursor =
                        mouse::Cursor::Available(Point::new(bounds.x + 8.0, bounds.y + 8.0));
                    let mut messages = Vec::new();
                    for event in [
                        mouse::Event::ButtonPressed(mouse::Button::Left),
                        mouse::Event::ButtonReleased(mouse::Button::Left),
                    ] {
                        let mut shell = Shell::new(
                            &window::Headless,
                            iced_runtime::core::shell::Waker::new(|| {}),
                            &mut messages,
                        );
                        element.as_widget_mut().update(
                            &mut tree,
                            &Event::Mouse(event),
                            Layout::new(&node),
                            cursor,
                            &renderer,
                            &mut shell,
                            &viewport,
                        );
                    }
                    assert_eq!(
                        messages,
                        if active {
                            vec![]
                        } else {
                            vec![Message::Device(1)]
                        }
                    );
                    if matches!(
                        feature,
                        FeatureId::Train | FeatureId::Validate | FeatureId::Predict
                    ) {
                        let editable = !active
                            && (feature == FeatureId::Train
                                || format == generated::ModelArtifactInputKind::Weights);
                        let mut radio = Target {
                            id: widget::Id::from(format!("{name}.precision.bf16")),
                            bounds: None,
                            focus_bounds: None,
                        };
                        element.as_widget_mut().operate(
                            &mut tree,
                            Layout::new(&node),
                            &renderer,
                            &mut radio,
                        );
                        let bounds = radio.bounds.unwrap();
                        assert_eq!(radio.focus_bounds, editable.then_some(bounds));
                        messages.clear();
                        element.as_widget_mut().update(
                            &mut tree,
                            &Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
                            Layout::new(&node),
                            mouse::Cursor::Available(bounds.center()),
                            &renderer,
                            &mut Shell::new(
                                &window::Headless,
                                iced_runtime::core::shell::Waker::noop(),
                                &mut messages,
                            ),
                            &viewport,
                        );
                        assert_eq!(
                            messages,
                            [if editable {
                                Message::Precision(generated::ComputePrecision::BFloat16)
                            } else {
                                Message::Ignore
                            }]
                        );
                    }
                }
            }
        }
    }
}
