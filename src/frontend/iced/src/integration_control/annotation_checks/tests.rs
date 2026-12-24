use crate::integration_control::annotation_checks::annotation_layout_scale;
use crate::integration_control::{Controller, CopyScaleStage, Phase};
use crate::view_model::ApplicationModel;
#[test]
fn annotation_layout_sequence_supports_initially_wide_and_narrow_scales() {
    let constraint = crate::generated::constraint_uiuiscale();
    let minimum = constraint.minimum.unwrap() as f32;
    let maximum = constraint.maximum.unwrap() as f32;
    assert_eq!(maximum, 1.75);
    for (original, initially_narrow) in [(1.0, false), (maximum, true)] {
        assert!((minimum..=maximum).contains(&original));
        let physical_width = 1500.0;
        let original_width = physical_width / original;
        assert_eq!(
            original_width < crate::view::PAGE_MIN_WIDTH,
            initially_narrow
        );
        let wide = annotation_layout_scale(original, original_width, false).unwrap();
        assert!(physical_width / wide >= crate::view::PAGE_MIN_WIDTH);
        let narrow = annotation_layout_scale(wide, physical_width / wide, true).unwrap();
        assert!(physical_width / narrow < crate::view::PAGE_MIN_WIDTH);
        let mut controller = Controller::new(
            false,
            false,
            String::new(),
            String::new(),
            "512".into(),
            "copy".into(),
        );
        controller.annotation_scenario.copy_original_scale = original;
        let model = ApplicationModel::default();
        drop(controller.annotation_scenario.copy_scale_transition(
            &mut controller.driver,
            &model,
            narrow,
            CopyScaleStage::Restore,
        ));
        assert_eq!(
            controller.annotation_scenario.copy_requested_scale,
            original
        );
        assert_eq!(
            controller.driver.phase,
            Phase::CopyAwaitScale(CopyScaleStage::Restore)
        );
    }
}

#[test]
fn annotation_narrow_scale_obeys_native_bounds_at_packaged_dpi_widths() {
    let constraint = crate::generated::constraint_uiuiscale();
    for (unscaled_width, current_scale) in
        [(1500.0, 1.0), (1280.0, 1.5), (1500.0, 1.75), (1000.0, 1.25)]
    {
        let logical_width = unscaled_width / current_scale;
        let scale = annotation_layout_scale(current_scale, logical_width, true)
            .expect("packaged width reaches narrow layout");
        assert!(f64::from(scale) >= constraint.minimum.unwrap());
        assert!(f64::from(scale) <= constraint.maximum.unwrap());
        assert!(unscaled_width / scale < crate::view::PAGE_MIN_WIDTH);
    }
    let maximum = constraint.maximum.unwrap() as f32;
    assert!(annotation_layout_scale(maximum, 1920.0 / maximum, true).is_err());
    assert!(annotation_layout_scale(1.0, 1920.0, true).is_err());
    assert!(annotation_layout_scale(1.0, f32::NAN, true).is_err());
}

pub(in crate::integration_control) fn prepare_control_probe(controller: &mut Controller) -> bool {
    let state = &controller.annotation_scenario;
    controller.probes.prepare_control_probe(
        &controller.widgets,
        state.copy_swatch_color,
        matches!(
            controller.driver.phase,
            Phase::CopyCapability | Phase::CopyCapabilityWait
        )
        .then_some((true, iced::Color::WHITE)),
    )
}

pub(in crate::integration_control) fn prepare_available_swatch(controller: &mut Controller) {
    let state = &mut controller.annotation_scenario;
    state.copy_swatch_color = [48.0, 80.0, 112.0];
}

pub(in crate::integration_control) fn assert_copy_completion(
    controller: &Controller,
    capability: bool,
    swatch: bool,
) {
    let state = &controller.annotation_scenario;
    assert_eq!(state.copy_capability_ready, capability);
    assert_eq!(state.copy_swatch_ready, swatch);
}

#[test]
fn populated_editor_keeps_properties_and_canvas_independent_of_object_count() {
    use crate::generated::{AnnotationColor, AnnotationTool, ClassName};
    use crate::view::annotation;
    use crate::view::shared::scroll::FindControl;
    use crate::view_model::test_support;
    use iced::advanced::{
        layout,
        renderer::Headless,
        widget::{self, Operation},
    };
    let mut model = test_support::bootstrapped();
    let ui = &mut model.annotation.snapshot.as_mut().unwrap().ui;
    ui.scene.categories = (0..6)
        .map(|i| ClassName {
            value: if i == 5 {
                "Long category name for a wrapped class choice".repeat(3)
            } else {
                format!("Class {i}")
            },
        })
        .collect();
    ui.scene.palette = (0..6)
        .map(|i| AnnotationColor {
            hue: i as f32 * 60.0,
            saturation: 1.0,
            value: 1.0,
        })
        .collect();
    ui.scene.objects = (0..50)
        .map(|i| test_support::annotation_object(i % 6))
        .collect();
    ui.editor.selectedobject = Some(49);
    ui.editor.selectedcategory = Some(1);
    ui.editor.tool = AnnotationTool::MaskPaint;
    let settings = crate::view::settings::installed_settings_model();
    let mut component = annotation::Component::default();
    component.rebase(&model);
    let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
        Default::default(),
        Some("wgpu"),
    ))
    .unwrap();
    let mut tree = widget::Tree::empty();
    for (width, height) in [
        (1500.0, 900.0),
        (1020.0, 740.0),
        (1920.0, 1080.0),
        (2560.0, 1440.0),
        (1500.0, 900.0),
    ] {
        let mut page = component.view(&model, &settings, None, width);
        tree.diff(&mut page);
        let node = page.as_widget_mut().layout(
            &mut tree,
            &renderer,
            &layout::Limits::new(iced::Size::ZERO, iced::Size::new(width, height)),
        );
        let mut bounds = |id: &str| {
            let mut find = FindControl::new(widget::Id::from(id.to_owned()));
            page.as_widget_mut().operate(
                &mut tree,
                iced::advanced::Layout::new(&node),
                &renderer,
                &mut widget::operation::black_box(&mut find),
            );
            let widget::operation::Outcome::Some(Some(found)) = find.finish() else {
                panic!("Missing {id}")
            };
            assert!(
                found.target.width > 0.0 && found.target.height > 0.0,
                "Missing {id}"
            );
            found.target
        };
        let canvas = bounds(annotation::WORKSPACE_ID);
        let column = bounds("workflow.workspace_and_advanced");
        let content = bounds("workflow.workspace");
        let right = bounds("workflow.diagnostics");
        assert!(content.is_within(&column.expand(0.001)));
        assert!(canvas.is_within(&content.expand(0.001)));
        let setup = bounds("workflow.setup");
        let gap = crate::studio::layout::number(crate::studio::layout::Number::PaneGap);
        assert!((column.x + column.width + gap - right.x).abs() < 0.01);
        assert!((setup.x + setup.width + gap - column.x).abs() < 0.01);
        assert!(setup.x.abs() < 0.01);
        assert!((right.x + right.width - width).abs() < 0.01);
        assert!((canvas.x - content.x).abs() < 0.01);
        assert!((canvas.width - content.width).abs() < 0.01);
        assert!(canvas.height > height * 0.75);
        assert!(canvas.y + canvas.height <= height);
        assert!(
            bounds("annotation.save")
                .is_within(&iced::Rectangle::with_size(iced::Size::new(width, height)))
        );
        let objects = bounds(annotation::OBJECT_LIST_ID);
        assert!(objects.height <= annotation::LIST_MAX_HEIGHT);
        assert!(bounds("annotation.object.49").y >= objects.y + objects.height);
        assert!(bounds("annotation.properties.apply").x > canvas.x + canvas.width);
        let brush = bounds("annotation.brush_radius");
        assert!(brush.y + brush.height <= canvas.y);
        for &tool in crate::generated::ANNOTATION_TOOL_VALUES {
            bounds(&annotation::tool_id(tool));
        }
        bounds("annotation.class.5");
    }
}
