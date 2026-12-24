use crate::fluent_theme::Element;
use crate::generated::{self, FeatureId};
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view_model::ApplicationModel;
use crate::view_model::selected_gpu_ordinals;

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
    if !Devices::supports(feature) {
        return Err("GPU settings unavailable".into());
    }
    let draft = settings.draft.as_ref().ok_or("Settings unavailable")?;
    let device = match message {
        Message::Device(device) => device,
        Message::Paired(paired) => {
            let request = &draft.workflows.train.request;
            if !Devices::supports_paired(feature)
                || !generated::training_pair_available(request.deviceids.len())
            {
                return Err("Worker pairing unavailable".into());
            }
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
            let request = &draft.workflows.train.request;
            let count = request.deviceids.len();
            if !Devices::supports_transport(feature)
                || !generated::training_pair_available(count)
                || generated::training_transport(
                    transport,
                    count,
                    !request.workerdevices.is_empty(),
                ) != transport
            {
                return Err("Worker transport unavailable".into());
            }
            return settings.edit(EditCadence::Immediate, |draft| {
                generated::edit_workflowstrainrequesttransport(draft, transport)
            });
        }
        Message::Precision(precision) => {
            if !Precision::selection(feature, draft).is_some_and(|setting| setting.native) {
                return Err("Native compute precision unavailable".into());
            }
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

pub(crate) struct Devices<'a> {
    pub(crate) workflow: FeatureId,
    pub(crate) empty: bool,
    pub(crate) editable: bool,
    pub(crate) training: Option<Ranks>,
    pub(crate) precision: Option<Precision>,
    inventory: &'a [generated::CudaDeviceFact],
    selection: &'a [i32],
}

pub(crate) struct Device {
    pub(crate) ordinal: i32,
    pub(crate) chosen: bool,
    pub(crate) editable: bool,
    pub(crate) label: String,
}

pub(crate) struct Ranks {
    pub(crate) workflow: FeatureId,
    pub(crate) pairing_available: bool,
    pub(crate) paired: bool,
    pub(crate) active: generated::TrainingTransport,
    pub(crate) order: String,
    count: usize,
}

impl Ranks {
    pub(crate) fn iter(&self) -> impl Iterator<Item = generated::TrainingTransport> {
        generated::TRAINING_TRANSPORT_VALUES
            .iter()
            .copied()
            .filter(|&mode| generated::training_transport(mode, self.count, self.paired) == mode)
    }
}

pub(crate) struct Precision {
    pub(crate) workflow: FeatureId,
    pub(crate) value: generated::ComputePrecision,
    pub(crate) native: bool,
}

impl Precision {
    fn selection(feature: FeatureId, draft: &generated::GuiSettingsState) -> Option<Self> {
        let (value, native) = match feature {
            FeatureId::Train => (draft.workflows.train.request.precision, true),
            FeatureId::Validate => (
                draft.workflows.validate.request.precision,
                draft.workflows.validate.modelinput == generated::ModelArtifactInputKind::Weights,
            ),
            FeatureId::Predict => (
                draft.workflows.predict.request.precision,
                draft.workflows.predict.modelinput == generated::ModelArtifactInputKind::Weights,
            ),
            _ => return None,
        };
        Some(Precision {
            workflow: feature,
            value,
            native,
        })
    }
    pub(crate) fn iter(&self) -> impl Iterator<Item = generated::ComputePrecision> {
        generated::COMPUTE_PRECISION_VALUES.iter().copied()
    }
}

impl Devices<'_> {
    pub(crate) const fn supports(feature: FeatureId) -> bool {
        matches!(
            feature,
            FeatureId::Train
                | FeatureId::Validate
                | FeatureId::Predict
                | FeatureId::Export
                | FeatureId::Live
        )
    }

    pub(crate) const fn supports_device(feature: FeatureId) -> bool {
        Self::supports(feature)
    }

    pub(crate) const fn supports_paired(feature: FeatureId) -> bool {
        matches!(feature, FeatureId::Train)
    }

    pub(crate) const fn supports_transport(feature: FeatureId) -> bool {
        Self::supports_paired(feature)
    }

    pub(crate) const fn supports_precision(feature: FeatureId) -> bool {
        matches!(
            feature,
            FeatureId::Train | FeatureId::Validate | FeatureId::Predict
        )
    }

    pub(crate) fn iter(&self) -> impl Iterator<Item = Device> {
        let can_remove = self.workflow == FeatureId::Train && self.selection.len() > 1;
        self.inventory
            .iter()
            .map(move |device| {
                let chosen = self.selection.contains(&device.ordinal);
                Device {
                    ordinal: device.ordinal,
                    chosen,
                    editable: self.editable && (!chosen || can_remove),
                    label: format!(
                        "GPU {} · {} · {:.2} GiB",
                        device.ordinal,
                        device.name,
                        device.totalvram as f64 / 1_073_741_824.0
                    ),
                }
            })
            .chain(
                self.selection
                    .iter()
                    .copied()
                    .filter(|&ordinal| self.inventory.iter().all(|fact| fact.ordinal != ordinal))
                    .map(move |ordinal| Device {
                        ordinal,
                        chosen: true,
                        editable: self.editable && can_remove,
                        label: format!("GPU {ordinal} · unavailable"),
                    }),
            )
    }
}

pub fn view<'a>(
    feature: FeatureId,
    model: &'a ApplicationModel,
    settings: &'a SettingsModel,
) -> Element<'a, Message> {
    use crate::studio::devices::{self, Action};
    assert!(
        Devices::supports(feature),
        "GPU panel requires a compute workflow"
    );
    let draft = settings.draft.as_ref();
    let selection = draft
        .map(|state| selected_gpu_ordinals(feature, state))
        .unwrap_or_default();
    let inventory = model
        .settings_snapshot
        .as_ref()
        .map(|state| state.cudadevices.as_slice())
        .unwrap_or_default();
    let editable = model.settings_edit_available()
        && !model.primary_action_active(feature)
        && !(feature == FeatureId::Train && settings.training_membership_pending());
    let training = draft.filter(|_| feature == FeatureId::Train).map(|draft| {
        let request = &draft.workflows.train.request;
        let paired = !request.workerdevices.is_empty();
        let ranks = if paired {
            request.workerdevices.as_slice()
        } else {
            selection
        };
        Ranks {
            workflow: feature,
            pairing_available: generated::training_pair_available(selection.len()),
            paired,
            active: generated::training_transport(request.transport, selection.len(), paired),
            count: selection.len(),
            order: ranks
                .iter()
                .map(i32::to_string)
                .collect::<Vec<_>>()
                .join(", "),
        }
    });
    let precision = draft.and_then(|state| Precision::selection(feature, state));
    let gpu = Devices {
        workflow: feature,
        empty: inventory.is_empty(),
        editable,
        training,
        precision,
        inventory,
        selection,
    };
    devices::view(&devices::State::default(), &gpu).map(move |action| match action {
        Action::GpuDevice(ordinal, checked) => {
            // Only Train supports removing a device from a multi-rank job.
            debug_assert!(checked || feature == FeatureId::Train);
            Message::Device(ordinal)
        }
        Action::GpuPaired(value) => Message::Paired(value),
        Action::GpuTransport(mode, checked) => {
            debug_assert!(checked, "the active transport is locked");
            Message::Transport(mode)
        }
        Action::GpuPrecision(value) => Message::Precision(value),
        Action::Ignored => Message::Ignore,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn gpu_actions_validate_the_current_workflow_and_model_before_editing() {
        let mut settings = crate::view::settings::installed_settings_model();
        settings
            .draft
            .as_mut()
            .unwrap()
            .workflows
            .predict
            .modelinput = generated::ModelArtifactInputKind::Onnx;
        let previous = settings.draft.clone();
        for (page, event) in [
            (
                FeatureId::Predict,
                Message::Precision(generated::ComputePrecision::Float16),
            ),
            (
                FeatureId::Export,
                Message::Precision(generated::ComputePrecision::Float32),
            ),
            (FeatureId::Validate, Message::Paired(true)),
            (
                FeatureId::Live,
                Message::Transport(generated::TrainingTransport::Ordinary),
            ),
            (FeatureId::Explore, Message::Device(0)),
        ] {
            assert!(update(page, &mut settings, event).is_err());
        }
        assert_eq!(settings.draft, previous);
        assert_eq!(settings.queued_len(), 0);
    }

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
