use crate::fluent_theme::Element;
use crate::generated::{self, FeatureId};
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view_model::ApplicationModel;
use crate::view_model::selected_gpu_ordinals;

/// Describes device, worker transport and native precision selections.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Message {
    /// Choose a device or toggle its membership in a training job.
    Device(
        /// Nonnegative CUDA ordinal requested by the selector.
        i32,
    ),
    /// Enable or disable paired training workers.
    Paired(
        /// Requested pairing state subject to device count support.
        bool,
    ),
    /// Change communication between training workers.
    Transport(
        /// Transport required to remain valid for the current devices and pairing mode.
        generated::TrainingTransport,
    ),
    /// Change compute precision for native model execution.
    Precision(
        /// Precision requested for the workflow's native weights.
        generated::ComputePrecision,
    ),
    /// Discard input from a disabled GPU control before invoking the editor.
    Ignore,
}

/// Derive worker order and a compatible transport from selected devices and pairing.
fn worker_configuration(
    devices: &[i32],
    paired: bool,
    transport: generated::TrainingTransport,
) -> (Vec<i32>, generated::TrainingTransport) {
    let workers = generated::training_worker_devices(devices, paired);
    let transport = generated::training_transport(transport, devices.len(), !workers.is_empty());
    (workers, transport)
}

/// Apply supported GPU changes, retaining at least one training device and updating NUMA and worker
/// assignments together.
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
            let (workers, transport) =
                worker_configuration(&request.deviceids, paired, request.transport);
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
        let (workers, transport) = worker_configuration(
            &devices,
            !request.workerdevices.is_empty(),
            request.transport,
        );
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

/// Projects CUDA inventory and execution choices for a compute workflow.
pub(crate) struct Devices<'a> {
    /// Feature receiving device and execution edits.
    pub(crate) workflow: FeatureId,
    /// Whether no CUDA devices were reported.
    pub(crate) empty: bool,
    /// Allow edits while the workflow is inactive and settings are editable, also requiring settled
    /// model membership for Train.
    pub(crate) editable: bool,
    /// Rank and transport controls available for training drafts.
    pub(crate) training: Option<Ranks>,
    /// Native precision settings when defined for this workflow.
    pub(crate) precision: Option<Precision>,
    /// Borrowed CUDA facts from the installed settings snapshot.
    inventory: &'a [generated::CudaDeviceFact],
    /// Draft device ordinals including any no longer discovered.
    selection: &'a [i32],
}

/// Describes a detected GPU or a missing selected device.
pub(crate) struct Device {
    /// CUDA device number retained for selection messages.
    pub(crate) ordinal: i32,
    /// Whether this ordinal belongs to the draft selection.
    pub(crate) chosen: bool,
    /// Whether selecting or removing this device is permitted.
    pub(crate) editable: bool,
    /// Device name and GiB capacity or an unavailable marker.
    pub(crate) label: String,
}

/// Shows training worker ordering and communication choices.
pub(crate) struct Ranks {
    /// Training workflow owning these rank settings.
    pub(crate) workflow: FeatureId,
    /// Whether the selected device count permits worker pairing.
    pub(crate) pairing_available: bool,
    /// Whether an explicit worker device list is present.
    pub(crate) paired: bool,
    /// Effective transport after reconciling pairing and device count.
    pub(crate) active: generated::TrainingTransport,
    /// Comma-separated CUDA ordinals in worker order.
    pub(crate) order: String,
    /// Selected device count used to test transport applicability.
    count: usize,
}

impl Ranks {
    /// Yield only transports preserved by native compatibility rules.
    pub(crate) fn iter(&self) -> impl Iterator<Item = generated::TrainingTransport> {
        generated::TRAINING_TRANSPORT_VALUES
            .iter()
            .copied()
            .filter(|&mode| generated::training_transport(mode, self.count, self.paired) == mode)
    }
}

/// Presents a compute precision preference and its applicability.
pub(crate) struct Precision {
    /// Workflow whose precision setting is displayed.
    pub(crate) workflow: FeatureId,
    /// Compute precision currently stored in the request.
    pub(crate) value: generated::ComputePrecision,
    /// Whether the page uses native training or a weights input eligible for editing.
    pub(crate) native: bool,
}

impl Precision {
    /// Resolve precision for Train, Validate or Predict, restricting inference edits to weights
    /// inputs.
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
    /// Yield all generated native compute precision options.
    pub(crate) fn iter(&self) -> impl Iterator<Item = generated::ComputePrecision> {
        generated::COMPUTE_PRECISION_VALUES.iter().copied()
    }
}

impl Devices<'_> {
    /// Identify the five compute workflows offering GPU controls.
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

    /// Check whether the requested workflow permits CUDA device selection.
    pub(crate) const fn supports_device(feature: FeatureId) -> bool {
        Self::supports(feature)
    }

    /// Limit paired worker configuration to Train.
    pub(crate) const fn supports_paired(feature: FeatureId) -> bool {
        matches!(feature, FeatureId::Train)
    }

    /// Restrict worker communication choices to training.
    pub(crate) const fn supports_transport(feature: FeatureId) -> bool {
        Self::supports_paired(feature)
    }

    /// Check static precision support for Train, Validate and Predict.
    pub(crate) const fn supports_precision(feature: FeatureId) -> bool {
        matches!(
            feature,
            FeatureId::Train | FeatureId::Validate | FeatureId::Predict
        )
    }

    /// Append missing selected devices after discovered GPUs, allowing removal only from
    /// multi-device training selections.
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
                crate::view_model::missing_gpu_ordinals(self.selection, self.inventory).map(
                    move |ordinal| Device {
                        ordinal,
                        chosen: true,
                        editable: self.editable && can_remove,
                        label: format!("GPU {ordinal} · unavailable"),
                    },
                ),
            )
    }
}

/// Render device and precision controls for a compute workflow, panicking if the feature lacks GPU
/// support.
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
        use iced::advanced::{Layout, layout, widget};
        use iced::{Event, Point, Rectangle, Size, mouse};
        let renderer = crate::test_support::widgets::renderer();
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
                        let mut shell = crate::test_support::widgets::shell(&mut messages);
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
                            &mut crate::test_support::widgets::shell(&mut messages),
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
