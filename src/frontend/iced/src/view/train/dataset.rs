pub(crate) mod progress;

/// Toggle identity for inferring split paths from the compiled directory.
pub(crate) const INFER_SPLITS_ID: &str = "train.dataset.infer_splits";

use crate::fluent_theme::Element;
use crate::generated::{
    self as native, CompileBackend, CompileFormat, FeatureId, SettingsLeafConstraint,
    TrainViewState,
};
use crate::studio::{dataset_settings, train_dataset};
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view::shared::learning_profiles::LearningProfiles;
use crate::view_model::ApplicationModel;

/// Reuses Studio's typed dataset configuration actions.
pub(crate) use dataset_settings::Action;

/// Describes what remains after handling dataset settings input.
#[derive(Debug, Clone)]
pub enum Outcome {
    /// No application action is needed for this input.
    Ignored,
    /// Persist the accepted dataset configuration changes.
    SettingsEdited(
        /// Submission timing for the dataset edits.
        EditSchedule,
    ),
    /// Open the picker for a dataset settings field.
    Browse(
        /// Stable ID of the field requesting path selection.
        u64,
    ),
}

/// Debounce dataset changes, pairing dependent field updates and rejecting unrepresentable shard
/// counts.
pub fn update(model: &mut SettingsModel, message: Action) -> Result<Outcome, String> {
    let cadence = EditCadence::Debounced;
    let schedule = match message {
        Action::Ignored | Action::DataOptions => return Ok(Outcome::Ignored),
        Action::DataBenchmark(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompilebenchmarkdatasetoverride(draft, value)
        })?,
        Action::DataDataset(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainbenchmarkselectiondataset(draft, value)
        })?,
        Action::DataValidation(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainbenchmarkselectionvalidation(draft, value)
        })?,
        Action::DataMasks(value) => model.edit(cadence, |draft| {
            native::edit_workflowstrainbenchmarkselectioncoconutmasks(draft, value)
        })?,
        Action::DataValMasks(value) => model.edit(cadence, |draft| {
            native::edit_workflowstrainbenchmarkselectionvalidation(
                draft,
                if value {
                    native::CoconutValidation::CoconutStock
                } else {
                    native::CoconutValidation::Stock
                },
            )
        })?,
        Action::DataUnlabeled(value) => model.edit(cadence, |draft| {
            native::edit_workflowstrainbenchmarkselectionincludeunlabeled(draft, value)
        })?,
        Action::DataObjects(value) => model.edit(cadence, |draft| {
            native::edit_workflowstrainbenchmarkselectionincludeobjects365(draft, value)
        })?,
        Action::DataRecover(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainbenchmarkselectionrecoverdroppedmasks(draft, value)
        })?,
        Action::DataSource(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraindatasetsourcedir(draft, value)
        })?,
        Action::DataCompiledDirectory(value) => model.edit_group(cadence, |draft| {
            [
                crate::generated::edit_workflowstraincompileddatasetdir(draft, value),
                crate::generated::edit_workflowstrainusecompileddirectorydefaults(draft, true),
            ]
        })?,
        Action::DataInferSplits(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainusecompileddirectorydefaults(draft, value)
        })?,
        Action::DataTrainSplit(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequesttraincompiledpath(draft, value)
        })?,
        Action::DataValidationSplit(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestvalcompiledpath(draft, value)
        })?,
        Action::DataTestSplit(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequesttestcompiledpath(draft, value)
        })?,
        Action::DataFormat(tensor) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompileoutputformat(
                draft,
                if tensor {
                    CompileFormat::Tensor13
                } else {
                    CompileFormat::Legacy12
                },
            )
        })?,
        Action::DataRaw(raw) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompileoutputbackend(
                draft,
                if raw {
                    CompileBackend::RawRegion
                } else {
                    CompileBackend::File
                },
            )
        })?,
        Action::DataBudgetChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompileoutputbytebudget(draft, value)
        })?,
        Action::DataShardsChanged(value) => {
            let count = u32::try_from(value).map_err(|_| "Shard count is too large")?;
            model.edit_group(cadence, |draft| {
                let mut paths = draft.workflows.train.compileoutput.destinations.clone();
                paths.truncate(count as usize);
                [
                    crate::generated::edit_workflowstraincompileoutputshards(draft, count),
                    crate::generated::edit_workflowstraincompileoutputdestinations(draft, paths),
                ]
            })?
        }
        Action::DataDestination(index, value) => model.edit(cadence, |draft| {
            let output = &draft.workflows.train.compileoutput;
            let mut paths = output.destinations.clone();
            if index < output.shards as usize {
                paths.resize(output.shards as usize, String::new());
                paths[index] = value;
                if paths.iter().all(String::is_empty) {
                    paths.clear();
                }
            }
            crate::generated::edit_workflowstraincompileoutputdestinations(draft, paths)
        })?,
        Action::DataOverwrite(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainoverwritecompileddataset(draft, value)
        })?,
        Action::DataResizeMode(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompileresizemode(draft, value)
        })?,
        Action::ResizeInvoke(method, perceptual) => model.edit_group(cadence, |draft| {
            [
                crate::generated::edit_workflowstraincompileresizemethod(draft, method),
                crate::generated::edit_workflowstraincompileperceptualdownscale(draft, perceptual),
            ]
        })?,
        Action::DataCompileDimensions(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompiledimensions(draft, value)
        })?,
        Action::DataResolutionChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestresolution(draft, value)
        })?,
        Action::DataBrowse(id) => return Ok(Outcome::Browse(id)),
    };
    Ok(Outcome::SettingsEdited(schedule))
}

/// Control identity used to expand compilation settings.
pub(crate) const OPTIONS_ID: &str = "train.dataset.options";

/// Supplies training dataset controls with current compilation availability.
pub(crate) struct CompileAction<'a> {
    /// Borrowed training draft if settings are installed.
    pub(crate) train: Option<&'a TrainViewState>,
    /// Whether dataset compilation is running.
    pub(crate) active: bool,
    /// Whether cancellation of active compilation has been requested.
    pub(crate) cancelling: bool,
    /// Whether the current compile operation accepts cancellation.
    pub(crate) stop: bool,
    /// Whether compilation is idle, settings have settled and a start request is permitted.
    pub(crate) compile: bool,
}

impl crate::studio::Page for CompileAction<'_> {
    /// Associate dataset compilation actions with Train.
    const FEATURE: FeatureId = FeatureId::Train;
}

/// Present compile or stop controls with progress and settled learning profile choices.
pub fn view<'a>(
    train: Option<&'a TrainViewState>,
    model: &'a ApplicationModel,
    settled: bool,
) -> Element<'a, train_dataset::Action> {
    let dataset = model.workflow.dataset.as_ref();
    let active = dataset.is_some_and(|state| state.active);
    let profiles = LearningProfiles::new(
        model,
        FeatureId::Train,
        train.map(|train| train.learningprofile.as_str()),
        settled && !active && model.execution_edit_submission_available(FeatureId::Train),
    );
    let action = CompileAction {
        train,
        active,
        cancelling: progress::cancelling(dataset),
        stop: active && model.dataset_stop_available(),
        compile: !active && settled && model.dataset_compile_available(),
    };
    train_dataset::view(
        &train_dataset::State::default(),
        &action,
        &profiles,
        progress::view(dataset),
    )
}

/// Combines dataset configuration, file picker identities and numeric limits.
pub(crate) struct DatasetControls<'a> {
    /// Training settings supplying paths, compilation and benchmark choices.
    pub(crate) train: &'a TrainViewState,
    /// Whether detailed dataset controls are expanded.
    pub(crate) open: bool,
    /// Whether the options toggle is available.
    pub(crate) options: bool,
    /// Whether general dataset settings accept changes.
    pub(crate) editable: bool,
    /// Whether choices can change outside an active compilation.
    pub(crate) selectable: bool,
    /// Stable field ID for the input dataset directory.
    pub(crate) source_id: u64,
    /// Stable field ID for the compiled dataset destination.
    pub(crate) output_id: u64,
    /// Picker field for the explicit compiled training split.
    pub(crate) train_id: u64,
    /// Picker field for the explicit compiled validation split.
    pub(crate) validation_id: u64,
    /// Picker field for the independently chosen test split.
    pub(crate) test_id: u64,
    /// Native range for requested training resolution in pixels.
    pub(crate) resolution: SettingsLeafConstraint,
    /// Native limits on the number of compiled output shards.
    pub(crate) shards: SettingsLeafConstraint,
    /// Configured shard count widened for the numeric control.
    pub(crate) shard_count: u64,
    /// Constraint on the compiled output byte budget.
    pub(crate) budget: SettingsLeafConstraint,
    /// Stable field ID for per-shard output paths.
    pub(crate) destinations_id: u64,
}

impl crate::studio::Page for DatasetControls<'_> {
    /// Bind dataset options to Train settings.
    const FEATURE: FeatureId = FeatureId::Train;
}

/// Describes one configured output shard and its destination.
pub(crate) struct Shard<'a> {
    /// Zero-based shard position used when changing its path.
    pub(crate) index: usize,
    /// Borrowed destination or empty text for an unspecified path.
    pub(crate) path: &'a str,
}

impl DatasetControls<'_> {
    /// Yield a destination field for each requested shard, including unspecified paths.
    pub(crate) fn iter(&self) -> impl Iterator<Item = Shard<'_>> {
        let layout = &self.train.compileoutput;
        (0..layout.shards as usize).map(move |index| Shard {
            index,
            path: layout.destinations.get(index).map_or("", String::as_str),
        })
    }
}

/// Render compilation options from the draft or occupy no vertical space before installation.
pub fn options<'a>(
    train: Option<&'a TrainViewState>,
    model: &'a ApplicationModel,
    enabled: bool,
    open: bool,
) -> Element<'a, Action> {
    let Some(train) = train else {
        return iced::widget::space::vertical().height(0).into();
    };
    let resize = crate::view::workflow::fields::ResizeOptions::new(
        "train.dataset.resampling",
        train.compileresizemethod,
        Some(train.compileperceptualdownscale),
        enabled,
    );
    let facts = DatasetControls {
        train,
        open,
        options: true,
        editable: enabled,
        selectable: enabled
            && !model
                .workflow
                .dataset
                .as_ref()
                .is_some_and(|state| state.active),
        source_id: native::constraint_workflowstraindatasetsourcedir().stable_field_id,
        output_id: native::constraint_workflowstraincompileddatasetdir().stable_field_id,
        train_id: native::constraint_workflowstrainrequesttraincompiledpath().stable_field_id,
        validation_id: native::constraint_workflowstrainrequestvalcompiledpath().stable_field_id,
        test_id: native::constraint_workflowstrainrequesttestcompiledpath().stable_field_id,
        resolution: native::constraint_workflowstrainrequestresolution(),
        shards: native::constraint_workflowstraincompileoutputshards(),
        shard_count: u64::from(train.compileoutput.shards),
        budget: native::constraint_workflowstraincompileoutputbytebudget(),
        destinations_id: native::constraint_workflowstraincompileoutputdestinations()
            .stable_field_id,
    };
    dataset_settings::view(&dataset_settings::State::default(), &facts, &resize)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::generated::{
        BenchmarkDatasetVariant, CoconutValidation, ImageResizeMode, RgbResizeMethod,
    };
    use crate::view::settings::installed_settings_model;

    #[test]
    fn active_compilation_disables_only_new_selection_radios() {
        use iced::advanced::{Layout, layout, widget};
        use iced::{Event, Point, Rectangle, Size, mouse};
        struct Bounds(std::collections::BTreeMap<String, Rectangle>);
        impl widget::Operation for Bounds {
            fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
                operate(self);
            }
            fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
                for control in [
                    super::super::BENCHMARK_COCO_ID,
                    super::super::BENCHMARK_CUSTOM_ID,
                    super::super::BENCHMARK_COCONUT_ID,
                    super::super::COCONUT_VALIDATION_ID,
                    super::super::STOCK_VALIDATION_ID,
                    super::super::COCONUT_STOCK_ID,
                    super::super::RECOVER_DROPPED_MASKS_ID,
                    "train.dataset.resize.letterbox",
                ] {
                    if id == Some(&widget::Id::from(control)) {
                        self.0.insert(control.to_owned(), bounds);
                    }
                }
            }
        }
        let renderer = crate::test_support::widgets::renderer();
        let mut model = crate::view_model::test_support::bootstrapped();
        model.workflow.dataset.as_mut().unwrap().active = true;
        let settings = installed_settings_model();
        let mut train = settings.draft.as_ref().unwrap().workflows.train.clone();
        train.compilebenchmarkdatasetoverride = true;
        train.benchmarkselection.dataset = BenchmarkDatasetVariant::Coconut;
        let mut element = options(Some(&train), &model, true, true);
        let mut tree = widget::Tree::new(&element);
        tree.diff(&mut element);
        let size = Size::new(1000.0, 4000.0);
        let node =
            element
                .as_widget_mut()
                .layout(&mut tree, &renderer, &layout::Limits::new(size, size));
        let mut bounds = Bounds(Default::default());
        element
            .as_widget_mut()
            .operate(&mut tree, Layout::new(&node), &renderer, &mut bounds);
        assert_eq!(bounds.0.len(), 8);
        for (control, rectangle) in &bounds.0 {
            let mut messages = Vec::new();
            let mut shell = crate::test_support::widgets::shell(&mut messages);
            element.as_widget_mut().update(
                &mut tree,
                &Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)),
                Layout::new(&node),
                mouse::Cursor::Available(Point::new(rectangle.x + 8.0, rectangle.center_y())),
                &renderer,
                &mut shell,
                &Rectangle::new(Point::ORIGIN, size),
            );
            if control == super::super::RECOVER_DROPPED_MASKS_ID {
                assert!(messages.is_empty());
                continue;
            }
            assert_eq!(messages.len(), 1);
            if control == "train.dataset.resize.letterbox" {
                assert!(matches!(
                    messages[0],
                    Action::DataResizeMode(ImageResizeMode::Letterbox)
                ));
            } else {
                assert!(matches!(messages[0], Action::Ignored));
            }
        }
    }

    #[test]
    fn benchmark_choices_retain_hidden_settings_and_emit_only_debounced_edits() {
        let mut model = installed_settings_model();
        let train = &model.draft.as_ref().unwrap().workflows.train;
        assert_eq!(
            train.benchmarkselection.dataset,
            BenchmarkDatasetVariant::CocoCustom
        );
        assert_eq!(
            train.benchmarkselection.validation,
            CoconutValidation::Coconut
        );
        assert!(!train.benchmarkselection.recoverdroppedmasks);
        for action in [
            Action::DataDataset(BenchmarkDatasetVariant::Coco),
            Action::DataMasks(true),
            Action::DataValMasks(true),
            Action::DataUnlabeled(true),
            Action::DataObjects(true),
        ] {
            assert!(matches!(
                update(&mut model, action),
                Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
            ));
        }
        let recipe = &model
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .train
            .benchmarkselection;
        assert!(recipe.coconutmasks && recipe.includeunlabeled && recipe.includeobjects365);
        assert_eq!(recipe.validation, CoconutValidation::CoconutStock);
        assert!(matches!(
            update(&mut model, Action::DataRecover(true)),
            Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
        ));
        for dataset in [
            BenchmarkDatasetVariant::Coconut,
            BenchmarkDatasetVariant::Coco,
            BenchmarkDatasetVariant::CocoCustom,
        ] {
            assert!(matches!(
                update(&mut model, Action::DataDataset(dataset)),
                Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
            ));
            for validation in [
                CoconutValidation::Stock,
                CoconutValidation::CoconutStock,
                CoconutValidation::Coconut,
            ] {
                assert!(matches!(
                    update(&mut model, Action::DataValidation(validation)),
                    Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
                ));
                for enabled in [true, false, true] {
                    update(&mut model, Action::DataBenchmark(enabled)).unwrap();
                    let train = &model.draft.as_ref().unwrap().workflows.train;
                    assert_eq!(train.benchmarkselection.dataset, dataset);
                    assert_eq!(train.benchmarkselection.validation, validation);
                    assert!(train.benchmarkselection.recoverdroppedmasks);
                }
            }
        }
        let before = model.draft.clone();
        assert!(matches!(
            update(&mut model, Action::Ignored),
            Ok(Outcome::Ignored)
        ));
        assert_eq!(model.draft, before);
        assert!(matches!(
            crate::view::train::Component::default().update(
                &mut model,
                crate::view::train::Message::Compilation(train_dataset::Action::DatasetCompile),
            ),
            Ok(Some(crate::view::train::Outcome::CompileRequested))
        ));
        assert_eq!(model.draft, before);
    }

    #[test]
    fn benchmark_operations_expose_only_visible_controls() {
        use iced::advanced::{Layout, layout, widget};
        use iced::{Rectangle, Size};
        struct Controls(usize);
        impl widget::Operation for Controls {
            fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
                operate(self);
            }
            fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
                if bounds.height > 0.0
                    && [
                        super::super::BENCHMARK_COCO_ID,
                        super::super::BENCHMARK_CUSTOM_ID,
                        super::super::BENCHMARK_COCONUT_ID,
                        "train.dataset.coco.train_masks",
                        "train.dataset.coco.val_masks",
                        "train.dataset.coco.unlabeled",
                        "train.dataset.coco.objects365",
                        super::super::RECOVER_DROPPED_MASKS_ID,
                        super::super::COCONUT_VALIDATION_ID,
                        super::super::STOCK_VALIDATION_ID,
                        super::super::COCONUT_STOCK_ID,
                    ]
                    .iter()
                    .any(|control| id == Some(&widget::Id::from(*control)))
                {
                    self.0 += 1;
                }
            }
        }
        let renderer = crate::test_support::widgets::renderer();
        let settings = installed_settings_model();
        let mut train = settings.draft.as_ref().unwrap().workflows.train.clone();
        let model = crate::view_model::test_support::bootstrapped();
        for (override_enabled, variant, count) in [
            (false, BenchmarkDatasetVariant::CocoCustom, 0),
            (true, BenchmarkDatasetVariant::CocoCustom, 3),
            (true, BenchmarkDatasetVariant::Coconut, 7),
            (true, BenchmarkDatasetVariant::Coco, 7),
            (false, BenchmarkDatasetVariant::Coconut, 0),
        ] {
            train.compilebenchmarkdatasetoverride = override_enabled;
            train.benchmarkselection.dataset = variant;
            for enabled in [true, false] {
                let mut element = options(Some(&train), &model, enabled, true);
                let mut tree = widget::Tree::new(&element);
                tree.diff(&mut element);
                let node = element.as_widget_mut().layout(
                    &mut tree,
                    &renderer,
                    &layout::Limits::new(Size::ZERO, Size::new(200.0, 4000.0)),
                );
                let mut controls = Controls(0);
                element.as_widget_mut().operate(
                    &mut tree,
                    Layout::new(&node),
                    &renderer,
                    &mut controls,
                );
                assert_eq!(controls.0, count);
            }
        }
    }

    #[test]
    fn tensor_layout_edits_keep_split_paths_and_independent_storage() {
        let mut model = installed_settings_model();
        let before = model
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .train
            .request
            .traincompiledpath
            .clone();
        for change in [
            Action::DataFormat(true),
            Action::DataShardsChanged(2),
            Action::DataBudgetChanged(8000000),
            Action::DataRaw(true),
            Action::DataDestination(1, "/dev/mmltk-nvme-b".into()),
            Action::DataDestination(0, "/dev/mmltk-nvme-a".into()),
        ] {
            update(&mut model, change).unwrap();
        }
        let train = &model.draft.as_ref().unwrap().workflows.train;
        assert_eq!(train.request.traincompiledpath, before);
        assert_eq!(train.compileoutput.shards, 2);
        assert_eq!(train.compileoutput.bytebudget, 8000000);
        assert_eq!(train.compileoutput.destinations.len(), 2);
        assert_eq!(train.compileoutput.backend, CompileBackend::RawRegion);
        assert_eq!(train.compileoutput.format, CompileFormat::Tensor13);
    }

    #[test]
    fn resize_method_radios_settle_together_and_preserve_geometry() {
        let mut model = installed_settings_model();
        assert_eq!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .compileresizemode,
            ImageResizeMode::Stretch
        );
        for (method, perceptual) in [
            (RgbResizeMethod::Native, true),
            (RgbResizeMethod::TorchBilinear, false),
            (RgbResizeMethod::TorchBilinearAntialias, false),
            (RgbResizeMethod::Native, false),
            (RgbResizeMethod::Native, true),
        ] {
            assert!(matches!(
                update(&mut model, Action::ResizeInvoke(method, perceptual)),
                Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
            ));
            let train = &model.draft.as_ref().unwrap().workflows.train;
            assert_eq!(train.compileresizemethod, method);
            assert_eq!(train.compileperceptualdownscale, perceptual);
            assert_eq!(train.compileresizemode, ImageResizeMode::Stretch);
        }
        for mode in [ImageResizeMode::Letterbox, ImageResizeMode::Stretch] {
            assert!(matches!(
                update(&mut model, Action::DataResizeMode(mode)),
                Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
            ));
            let train = &model.draft.as_ref().unwrap().workflows.train;
            assert_eq!(train.compileresizemode, mode);
            assert!(train.compileperceptualdownscale);
        }
    }

    #[test]
    fn inference_toggles_retain_optional_test_path() {
        let mut model = installed_settings_model();
        update(
            &mut model,
            Action::DataTestSplit("/retained/test.bin".into()),
        )
        .unwrap();
        for inferred in [false, true, false] {
            update(&mut model, Action::DataInferSplits(inferred)).unwrap();
            let train = &model.draft.as_ref().unwrap().workflows.train;
            assert_eq!(train.usecompileddirectorydefaults, inferred);
            assert_eq!(train.request.testcompiledpath, "/retained/test.bin");
        }
    }

    #[test]
    fn test_selection_and_clear_preserve_inference_and_other_inputs() {
        let mut model = installed_settings_model();
        let before = model.draft.as_ref().unwrap().workflows.train.clone();
        for path in ["/independent/test.bin", ""] {
            assert!(matches!(
                update(&mut model, Action::DataTestSplit(path.into())),
                Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
            ));
            let train = &model.draft.as_ref().unwrap().workflows.train;
            assert_eq!(train.request.testcompiledpath, path);
            assert_eq!(
                train.usecompileddirectorydefaults,
                before.usecompileddirectorydefaults
            );
            assert_eq!(
                train.request.traincompiledpath,
                before.request.traincompiledpath
            );
            assert_eq!(
                train.request.valcompiledpath,
                before.request.valcompiledpath
            );
        }
    }

    #[test]
    fn dataset_controls_retain_wayland_acceptance_identities() {
        assert_eq!(super::super::DATASET_SOURCE_ID, "train.dataset.source");
        assert_eq!(
            super::super::COMPILED_DIRECTORY_ID,
            "train.dataset.compiled_directory"
        );
        assert_eq!(
            super::super::COMPILE_RESOLUTION_ID,
            "train.dataset.resolution"
        );
        assert_eq!(
            super::super::COMPILE_DIMENSIONS_ID,
            "train.dataset.compile_dimensions"
        );
        let source = crate::generated::constraint_workflowstraindatasetsourcedir().stable_field_id;
        let compiled =
            crate::generated::constraint_workflowstraincompileddatasetdir().stable_field_id;
        assert!(
            crate::generated::FILE_DIALOGS
                .iter()
                .any(|dialog| dialog.stable_field_id == source)
        );
        assert!(
            crate::generated::FILE_DIALOGS
                .iter()
                .any(|dialog| dialog.stable_field_id == compiled)
        );
    }

    #[test]
    fn compile_dimensions_precedes_the_typed_resolution_edit() {
        let mut model = installed_settings_model();
        update(&mut model, Action::DataCompileDimensions(true)).unwrap();
        assert!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .compiledimensions
        );

        update(&mut model, Action::DataResolutionChanged(640)).unwrap();
        assert_eq!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .request
                .resolution,
            640
        );
    }

    #[test]
    fn benchmark_override_keeps_its_typed_debounced_edit() {
        let mut model = installed_settings_model();
        let original = model
            .draft
            .as_ref()
            .unwrap()
            .workflows
            .train
            .compilebenchmarkdatasetoverride;
        assert!(matches!(
            update(&mut model, Action::DataBenchmark(!original)),
            Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
        ));
        assert_eq!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .compilebenchmarkdatasetoverride,
            !original
        );
    }

    #[test]
    fn browse_messages_use_generated_field_identities() {
        let mut model = installed_settings_model();
        let source = crate::generated::constraint_workflowstraindatasetsourcedir().stable_field_id;
        let compiled =
            crate::generated::constraint_workflowstraincompileddatasetdir().stable_field_id;
        assert!(matches!(
            update(&mut model, Action::DataBrowse(source)),
            Ok(Outcome::Browse(id)) if id == source
        ));
        assert!(matches!(
            update(&mut model, Action::DataBrowse(compiled)),
            Ok(Outcome::Browse(id)) if id == compiled
        ));
    }
}
