use crate::integration_control::{DatasetTextKind, observe_dataset_text};
pub(crate) mod progress;

pub(crate) const INFER_SPLITS_ID: &str = "train.dataset.infer_splits";

use crate::fluent_theme::Element;
use crate::generated::{
    BenchmarkDatasetVariant, CoconutValidation, CompileBackend, CompileFormat, ImageResizeMode,
    RgbResizeMethod,
};
use crate::view::settings::{EditCadence, EditSchedule, SettingsModel};
use crate::view::shared::controls::button;
use crate::view::shared::controls::radio_choice;
use crate::view::shared::{card_section_divider, disclosure};
use iced::Fill;
use iced::widget::{checkbox, column, container, row, text};

#[derive(Debug, Clone)]
pub enum Message {
    Options,
    Ignore,
    BenchmarkChanged(bool),
    DatasetChanged(BenchmarkDatasetVariant),
    ValidationChanged(CoconutValidation),
    RecoverDroppedMasksChanged(bool),
    SourceChanged(String),
    CompiledDirectoryChanged(String),
    InferSplitsChanged(bool),
    TrainSplitChanged(String),
    ValidationSplitChanged(String),
    TestSplitChanged(String),
    OverwriteChanged(bool),
    FormatChanged(bool),
    RawChanged(bool),
    ShardsChanged(u64),
    BudgetChanged(u64),
    DestinationChanged(usize, String),
    CompileDimensionsChanged(bool),
    ResizeModeChanged(ImageResizeMode),
    ResizeMethodChanged(RgbResizeMethod, bool),
    ResolutionChanged(i32),
    Browse(u64),
    Compile,
    Stop,
}

#[derive(Debug, Clone)]
pub enum Outcome {
    Ignored,
    SettingsEdited(EditSchedule),
    Browse(u64),
    Compile,
    Stop,
}

pub fn update(model: &mut SettingsModel, message: Message) -> Result<Outcome, String> {
    let cadence = EditCadence::Debounced;
    let schedule = match message {
        Message::Ignore | Message::Options => return Ok(Outcome::Ignored),
        Message::BenchmarkChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompilebenchmarkdatasetoverride(draft, value)
        })?,
        Message::DatasetChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainbenchmarkselectiondataset(draft, value)
        })?,
        Message::ValidationChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainbenchmarkselectionvalidation(draft, value)
        })?,
        Message::RecoverDroppedMasksChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainbenchmarkselectionrecoverdroppedmasks(draft, value)
        })?,
        Message::SourceChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraindatasetsourcedir(draft, value)
        })?,
        Message::CompiledDirectoryChanged(value) => model.edit_group(cadence, |draft| {
            [
                crate::generated::edit_workflowstraincompileddatasetdir(draft, value),
                crate::generated::edit_workflowstrainusecompileddirectorydefaults(draft, true),
            ]
        })?,
        Message::InferSplitsChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainusecompileddirectorydefaults(draft, value)
        })?,
        Message::TrainSplitChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequesttraincompiledpath(draft, value)
        })?,
        Message::ValidationSplitChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestvalcompiledpath(draft, value)
        })?,
        Message::TestSplitChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequesttestcompiledpath(draft, value)
        })?,
        Message::FormatChanged(tensor) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompileoutputformat(
                draft,
                if tensor {
                    CompileFormat::Tensor13
                } else {
                    CompileFormat::Legacy12
                },
            )
        })?,
        Message::RawChanged(raw) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompileoutputbackend(
                draft,
                if raw {
                    CompileBackend::RawRegion
                } else {
                    CompileBackend::File
                },
            )
        })?,
        Message::BudgetChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompileoutputbytebudget(draft, value)
        })?,
        Message::ShardsChanged(value) => {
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
        Message::DestinationChanged(index, value) => model.edit(cadence, |draft| {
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
        Message::OverwriteChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainoverwritecompileddataset(draft, value)
        })?,
        Message::ResizeModeChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompileresizemode(draft, value)
        })?,
        Message::ResizeMethodChanged(method, perceptual) => model.edit_group(cadence, |draft| {
            [
                crate::generated::edit_workflowstraincompileresizemethod(draft, method),
                crate::generated::edit_workflowstraincompileperceptualdownscale(draft, perceptual),
            ]
        })?,
        Message::CompileDimensionsChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstraincompiledimensions(draft, value)
        })?,
        Message::ResolutionChanged(value) => model.edit(cadence, |draft| {
            crate::generated::edit_workflowstrainrequestresolution(draft, value)
        })?,
        Message::Browse(id) => return Ok(Outcome::Browse(id)),
        Message::Compile => return Ok(Outcome::Compile),
        Message::Stop => return Ok(Outcome::Stop),
    };
    Ok(Outcome::SettingsEdited(schedule))
}

pub(crate) const OPTIONS_ID: &str = "train.dataset.options";

pub fn view<'a>(
    train: Option<&'a crate::generated::TrainViewState>,
    model: &'a crate::view_model::ApplicationModel,
    settled: bool,
) -> Element<'a, Message> {
    let Some(train) = train else {
        return crate::view::shared::card("Dataset", "", text("Dataset settings unavailable"));
    };
    let dataset = model.workflow.dataset.as_ref();
    let active = dataset.is_some_and(|state| state.active);
    let action = if active {
        button(if progress::cancelling(dataset) {
            "Cancelling…"
        } else {
            "Cancel compilation"
        })
        .on_press_maybe(model.dataset_stop_available().then_some(Message::Stop))
    } else {
        button(if train.compilebenchmarkdatasetoverride {
            "Compile Benchmark Dataset"
        } else {
            "Compile Dataset"
        })
        .on_press_maybe((settled && model.dataset_compile_available()).then_some(Message::Compile))
        .style(crate::fluent_theme::button_primary)
    };
    crate::view::shared::identified(
        super::DATASET_CARD_ID,
        crate::view::shared::card(
            "Dataset",
            "",
            column![
                crate::view::shared::status_text(if train.usecompileddirectorydefaults {
                    format!("Compiled directory · {}", train.compileddatasetdir)
                } else {
                    format!("Train split · {}", train.request.traincompiledpath)
                })
                .size(12),
                column![
                    text(format!(
                        "Compile size · {} × {}",
                        train.request.resolution, train.request.resolution
                    )),
                    container(progress::view(dataset)).id(super::COMPILE_PROGRESS_ID),
                    iced::widget::keyed_column([(
                        active,
                        action
                            .width(Fill)
                            .focusable()
                            .id(super::COMPILE_DATASET_ID)
                            .into()
                    )]),
                ]
                .spacing(crate::view::workflow::FIELD_SPACING)
            ]
            .spacing(crate::view::workflow::FIELD_SPACING),
        ),
    )
}

fn output_settings<'a>(
    train: &'a crate::generated::TrainViewState,
    enabled: bool,
) -> Element<'a, Message> {
    use crate::view::workflow::fields::number_u64;
    let layout = &train.compileoutput;
    let tensor = layout.format == CompileFormat::Tensor13;
    let mut fields = column![
        checkbox(tensor)
            .focusable()
            .id("train.dataset.tensor")
            .label("Seekable tensor storage")
            .on_toggle_maybe(enabled.then_some(Message::FormatChanged))
    ]
    .spacing(crate::view::workflow::FIELD_SPACING);
    if tensor {
        let raw = layout.backend == CompileBackend::RawRegion;
        fields = fields.push(
            checkbox(raw)
                .focusable()
                .id("train.dataset.tensor.raw")
                .label("Dedicated raw partitions")
                .on_toggle_maybe(enabled.then_some(Message::RawChanged))
        ).push(number_u64(
            "Physical shards",
            u64::from(layout.shards),
            crate::generated::constraint_workflowstraincompileoutputshards(),
            enabled,
            Message::ShardsChanged,
        )).push(number_u64(
            "Maximum bytes",
            layout.bytebudget,
            crate::generated::constraint_workflowstraincompileoutputbytebudget(),
            enabled,
            Message::BudgetChanged,
        )).push(text(if raw {
            "Use an enrolled /dev/mmltk-nvme-… endpoint for each shard."
        } else {
            "Enter host directories or /host paths. Leave all blank to use the configured storage profile."
        }).size(12));
        let field = crate::generated::constraint_workflowstraincompileoutputdestinations();
        for index in 0..layout.shards as usize {
            let current = layout.destinations.get(index).map_or("", String::as_str);
            fields = fields.push(
                iced::widget::text_input(&format!("Shard {} destination", index + 1), current)
                    .id(format!("{}.{index}", field.stable_field_id))
                    .on_input_maybe(
                        enabled.then_some(move |path| Message::DestinationChanged(index, path)),
                    )
                    .width(Fill),
            );
        }
    }
    fields.into()
}

pub fn options<'a>(
    train: Option<&'a crate::generated::TrainViewState>,
    model: &'a crate::view_model::ApplicationModel,
    enabled: bool,
    open: bool,
) -> Element<'a, Message> {
    let Some(train) = train else {
        return iced::widget::space::vertical().height(0).into();
    };
    let benchmark_selection_enabled = enabled
        && !model
            .workflow
            .dataset
            .as_ref()
            .is_some_and(|state| state.active);
    let benchmark = column![
        checkbox(train.compilebenchmarkdatasetoverride)
            .focusable()
            .id(super::BENCHMARK_OVERRIDE_ID)
            .label("Compile Benchmark Dataset Override")
            .on_toggle_maybe(enabled.then_some(Message::BenchmarkChanged))
            .style(crate::fluent_theme::checkbox_benchmark),
        benchmark_choices(train, benchmark_selection_enabled),
    ];
    let fields = column![
        container(crate::view::workflow::fields::text_field(
            "Dataset source",
            crate::generated::constraint_workflowstraindatasetsourcedir().stable_field_id,
            &train.datasetsourcedir,
            enabled && !train.compilebenchmarkdatasetoverride,
            Message::SourceChanged,
        ))
        .id(super::DATASET_SOURCE_ID),
        button("Browse dataset source")
            .focusable()
            .id(super::DATASET_BROWSE_ID)
            .on_press_maybe(
                (enabled && !train.compilebenchmarkdatasetoverride).then_some(Message::Browse(
                    crate::generated::constraint_workflowstraindatasetsourcedir().stable_field_id,
                ))
            )
            .style(crate::fluent_theme::button_primary),
        container(crate::view::workflow::fields::text_field(
            "Compiled output",
            crate::generated::constraint_workflowstraincompileddatasetdir().stable_field_id,
            &train.compileddatasetdir,
            enabled,
            Message::CompiledDirectoryChanged,
        ))
        .id(super::COMPILED_DIRECTORY_ID),
        button("Browse compiled output")
            .focusable()
            .id("train.dataset.browse_compiled")
            .on_press_maybe(enabled.then_some(Message::Browse(
                crate::generated::constraint_workflowstraincompileddatasetdir().stable_field_id,
            )))
            .style(crate::fluent_theme::button_primary),
        crate::view::shared::controls::toggle_cell(
            "Infer train/validation splits",
            train.usecompileddirectorydefaults,
            enabled,
            Message::InferSplitsChanged,
        )
        .id(INFER_SPLITS_ID),
    ]
    .spacing(crate::view::workflow::FIELD_SPACING);
    let splits = column![
        crate::view::workflow::fields::text_field(
            "Train split override",
            crate::generated::constraint_workflowstrainrequesttraincompiledpath().stable_field_id,
            &train.request.traincompiledpath,
            enabled,
            Message::TrainSplitChanged,
        ),
        crate::view::workflow::fields::text_field(
            "Validation split override",
            crate::generated::constraint_workflowstrainrequestvalcompiledpath().stable_field_id,
            &train.request.valcompiledpath,
            enabled,
            Message::ValidationSplitChanged,
        ),
        crate::view::workflow::fields::text_field(
            "Test dataset (optional)",
            crate::generated::constraint_workflowstrainrequesttestcompiledpath().stable_field_id,
            &train.request.testcompiledpath,
            enabled,
            Message::TestSplitChanged,
        ),
    ]
    .spacing(crate::view::workflow::FIELD_SPACING);
    let paths = column![
        fields,
        disclosure(
            "train.dataset.splits",
            !train.usecompileddirectorydefaults,
            container(splits)
                .padding(iced::Padding::ZERO.top(crate::view::workflow::FIELD_SPACING))
        ),
        container(crate::view::workflow::fields::toggle(
            "Overwrite",
            train.overwritecompileddataset,
            enabled,
            Message::OverwriteChanged,
        ))
        .id("train.dataset.overwrite")
        .padding(iced::Padding::ZERO.top(crate::view::workflow::FIELD_SPACING)),
    ];
    let fields = column![
        container(crate::view::workflow::fields::toggle(
            "Compile dimensions",
            train.compiledimensions,
            enabled,
            Message::CompileDimensionsChanged,
        ))
        .id(super::COMPILE_DIMENSIONS_ID),
    ]
    .spacing(crate::view::workflow::FIELD_SPACING);
    let resize_radio = |id, label, mode| {
        radio_choice(
            id,
            label,
            train.compileresizemode == mode,
            enabled.then_some(Message::ResizeModeChanged(mode)),
            Message::Ignore,
        )
    };
    let fields = fields.push(
        row![
            resize_radio(
                "train.dataset.resize.stretch",
                "Stretch",
                ImageResizeMode::Stretch
            ),
            resize_radio(
                "train.dataset.resize.letterbox",
                "Letterbox",
                ImageResizeMode::Letterbox
            ),
        ]
        .spacing(crate::view::workflow::FIELD_SPACING),
    );
    let fields = fields.push(crate::view::workflow::fields::rgb_resize_method(
        "train.dataset.resampling",
        train.compileresizemethod,
        Some(train.compileperceptualdownscale),
        enabled,
        Message::ResizeMethodChanged,
    ));
    let dimensions = column![
        fields,
        disclosure(
            "train.dataset.compile_size",
            train.compiledimensions,
            container(
                container(crate::view::workflow::fields::number_i32(
                    "Compile size",
                    train.request.resolution,
                    crate::generated::constraint_workflowstrainrequestresolution(),
                    enabled,
                    Message::ResolutionChanged,
                ))
                .id(super::COMPILE_RESOLUTION_ID),
            )
            .padding(iced::Padding::ZERO.top(crate::view::workflow::FIELD_SPACING))
        ),
    ];
    // Zero outer spacing: each rule owns precisely its two-pixel gaps.
    let fields = column![
        benchmark,
        container(card_section_divider())
            .id("train.dataset.benchmark_divider")
            .width(Fill),
        paths,
        container(card_section_divider())
            .id("train.dataset.dimensions_divider")
            .width(Fill),
        dimensions,
        output_settings(train, benchmark_selection_enabled),
    ];
    column![
        crate::view::shared::controls::disclosure_button(
            OPTIONS_ID,
            "Compilation settings",
            open,
            Message::Options,
        )
        .width(Fill),
        disclosure(
            "train.dataset.options.fields",
            open,
            container(fields)
                .padding(crate::fluent_theme::CARD_PADDING)
                .style(crate::fluent_theme::container_card),
        ),
    ]
    .spacing(crate::view::workflow::FIELD_SPACING)
    .into()
}

fn benchmark_radio<'a, T: Copy + Eq + 'a>(
    label: &'a str,
    id: &'static str,
    value: T,
    selected: T,
    enabled: bool,
    message: fn(T) -> Message,
) -> Element<'a, Message> {
    observe_dataset_text(
        id,
        DatasetTextKind::Radio,
        radio_choice(
            id,
            label,
            value == selected,
            enabled.then(|| message(value)),
            Message::Ignore,
        ),
    )
}

fn benchmark_choices(
    train: &crate::generated::TrainViewState,
    enabled: bool,
) -> Element<'_, Message> {
    let mut children = column![observe_dataset_text(
        super::RECOVER_DROPPED_MASKS_ID,
        DatasetTextKind::Checkbox,
        checkbox(train.benchmarkselection.recoverdroppedmasks)
            .focusable()
            .id(super::RECOVER_DROPPED_MASKS_ID)
            .label("Recover dropped masks from original annotations")
            .text_size(12)
            .on_toggle_maybe(enabled.then_some(Message::RecoverDroppedMasksChanged))
    ),]
    .spacing(crate::view::workflow::FIELD_SPACING);
    for (label, description, id, description_id, value) in [
        (
            "Coconut validation",
            "COCO val2017 and Objects365 validation with Coconut annotations.",
            super::COCONUT_VALIDATION_ID,
            "train.dataset.validation.coconut.description",
            CoconutValidation::Coconut,
        ),
        (
            "Stock validation",
            "COCO val2017 with stock instance annotations.",
            super::STOCK_VALIDATION_ID,
            "train.dataset.validation.stock.description",
            CoconutValidation::Stock,
        ),
        (
            "Coconut stock",
            "COCO val2017 with Coconut enhanced annotations.",
            super::COCONUT_STOCK_ID,
            "train.dataset.validation.coconut_stock.description",
            CoconutValidation::CoconutStock,
        ),
    ] {
        children = children.push(
            column![
                benchmark_radio(
                    label,
                    id,
                    value,
                    train.benchmarkselection.validation,
                    enabled,
                    Message::ValidationChanged
                ),
                container(observe_dataset_text(
                    description_id,
                    DatasetTextKind::Description,
                    text(description).size(12)
                ))
                .padding(iced::Padding::ZERO.left(24)),
            ]
            .spacing(2),
        );
    }
    let recipes = column![
        benchmark_radio(
            "Coco custom",
            super::BENCHMARK_CUSTOM_ID,
            BenchmarkDatasetVariant::CocoCustom,
            train.benchmarkselection.dataset,
            enabled,
            Message::DatasetChanged
        ),
        benchmark_radio(
            "Coconut",
            super::BENCHMARK_COCONUT_ID,
            BenchmarkDatasetVariant::Coconut,
            train.benchmarkselection.dataset,
            enabled,
            Message::DatasetChanged
        ),
    ]
    .spacing(crate::view::workflow::FIELD_SPACING);
    disclosure(
        "train.dataset.benchmark_choices",
        train.compilebenchmarkdatasetoverride,
        container(column![
            recipes,
            disclosure(
                "train.dataset.coconut_options",
                train.benchmarkselection.dataset == BenchmarkDatasetVariant::Coconut,
                container(children).padding(
                    iced::Padding::ZERO
                        .left(16)
                        .top(crate::view::workflow::FIELD_SPACING)
                )
            ),
        ])
        .padding(iced::Padding::ZERO.top(crate::view::workflow::FIELD_SPACING)),
    )
    .into()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::view::settings::installed_settings_model;

    #[test]
    fn active_compilation_disables_only_new_selection_radios() {
        use iced::advanced::{Layout, Shell, layout, renderer::Headless, widget};
        use iced::{Event, Point, Rectangle, Size, mouse};
        struct Bounds(std::collections::BTreeMap<String, Rectangle>);
        impl widget::Operation for Bounds {
            fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
                operate(self);
            }
            fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
                for control in [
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
        let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("dataset interaction requires the container renderer");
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
        assert_eq!(bounds.0.len(), 7);
        for (control, rectangle) in &bounds.0 {
            let mut messages = Vec::new();
            let mut shell = Shell::new(
                &iced::window::Headless,
                iced_runtime::core::shell::Waker::new(|| {}),
                &mut messages,
            );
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
                    Message::ResizeModeChanged(ImageResizeMode::Letterbox)
                ));
            } else {
                assert!(matches!(messages[0], Message::Ignore));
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
        assert!(matches!(
            update(&mut model, Message::RecoverDroppedMasksChanged(true)),
            Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
        ));
        for dataset in [
            BenchmarkDatasetVariant::Coconut,
            BenchmarkDatasetVariant::CocoCustom,
        ] {
            assert!(matches!(
                update(&mut model, Message::DatasetChanged(dataset)),
                Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
            ));
            for validation in [
                CoconutValidation::Stock,
                CoconutValidation::CoconutStock,
                CoconutValidation::Coconut,
            ] {
                assert!(matches!(
                    update(&mut model, Message::ValidationChanged(validation)),
                    Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
                ));
                for enabled in [true, false, true] {
                    update(&mut model, Message::BenchmarkChanged(enabled)).unwrap();
                    let train = &model.draft.as_ref().unwrap().workflows.train;
                    assert_eq!(train.benchmarkselection.dataset, dataset);
                    assert_eq!(train.benchmarkselection.validation, validation);
                    assert!(train.benchmarkselection.recoverdroppedmasks);
                }
            }
        }
        let before = model.draft.clone();
        assert!(matches!(
            update(&mut model, Message::Ignore),
            Ok(Outcome::Ignored)
        ));
        assert_eq!(model.draft, before);
        assert!(matches!(
            update(&mut model, Message::Compile),
            Ok(Outcome::Compile)
        ));
        assert_eq!(model.draft, before);
    }

    #[test]
    fn benchmark_operations_expose_only_visible_controls() {
        use iced::advanced::{Layout, layout, renderer::Headless, widget};
        use iced::{Rectangle, Size};
        struct Controls(usize);
        impl widget::Operation for Controls {
            fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn widget::Operation)) {
                operate(self);
            }
            fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
                if bounds.height > 0.0
                    && [
                        super::super::BENCHMARK_CUSTOM_ID,
                        super::super::BENCHMARK_COCONUT_ID,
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
        let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
            Default::default(),
            Some("wgpu"),
        ))
        .expect("dataset visibility requires the container renderer");
        let settings = installed_settings_model();
        let mut train = settings.draft.as_ref().unwrap().workflows.train.clone();
        for (override_enabled, variant, count) in [
            (false, BenchmarkDatasetVariant::CocoCustom, 0),
            (true, BenchmarkDatasetVariant::CocoCustom, 2),
            (true, BenchmarkDatasetVariant::Coconut, 6),
            (false, BenchmarkDatasetVariant::Coconut, 0),
        ] {
            train.compilebenchmarkdatasetoverride = override_enabled;
            train.benchmarkselection.dataset = variant;
            for enabled in [true, false] {
                let mut element = benchmark_choices(&train, enabled);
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
            Message::FormatChanged(true),
            Message::ShardsChanged(2),
            Message::BudgetChanged(8000000),
            Message::RawChanged(true),
            Message::DestinationChanged(1, "/dev/mmltk-nvme-b".into()),
            Message::DestinationChanged(0, "/dev/mmltk-nvme-a".into()),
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
                update(&mut model, Message::ResizeMethodChanged(method, perceptual)),
                Ok(Outcome::SettingsEdited(EditSchedule::Debounce(_)))
            ));
            let train = &model.draft.as_ref().unwrap().workflows.train;
            assert_eq!(train.compileresizemethod, method);
            assert_eq!(train.compileperceptualdownscale, perceptual);
            assert_eq!(train.compileresizemode, ImageResizeMode::Stretch);
        }
        for mode in [ImageResizeMode::Letterbox, ImageResizeMode::Stretch] {
            assert!(matches!(
                update(&mut model, Message::ResizeModeChanged(mode)),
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
            Message::TestSplitChanged("/retained/test.bin".into()),
        )
        .unwrap();
        for inferred in [false, true, false] {
            update(&mut model, Message::InferSplitsChanged(inferred)).unwrap();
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
                update(&mut model, Message::TestSplitChanged(path.into())),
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
        update(&mut model, Message::CompileDimensionsChanged(true)).unwrap();
        assert!(
            model
                .draft
                .as_ref()
                .unwrap()
                .workflows
                .train
                .compiledimensions
        );

        update(&mut model, Message::ResolutionChanged(640)).unwrap();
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
            update(&mut model, Message::BenchmarkChanged(!original)),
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
            update(&mut model, Message::Browse(source)),
            Ok(Outcome::Browse(id)) if id == source
        ));
        assert!(matches!(
            update(&mut model, Message::Browse(compiled)),
            Ok(Outcome::Browse(id)) if id == compiled
        ));
    }
}
