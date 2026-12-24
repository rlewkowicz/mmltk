use super::{Effect, border};
use crate::fluent_theme::Element;
use crate::view::shared::transition::tests::renderer as test_renderer;
use iced::advanced::widget::{Operation, operation};
use iced::advanced::{Layout, Renderer as _, layout, mouse, renderer, widget};
use iced::widget::{shader::Viewport, space, text, text_input, tooltip};
use iced::{Color, Rectangle, Size, Vector};

fn decorate<'a, M: 'a>(child: Element<'a, M>, active: bool) -> Element<'a, M> {
    Effect {
        continuous: true,
        progress_border: active,
        width: 2.0,
        radius: 4.0,
        animation: None,
    }
    .wrap(child)
}

#[test]
fn focused_child_keeps_its_selection_hit_area_and_overlay() {
    let renderer = test_renderer();
    let bounds = Rectangle::with_size(Size::new(180.0, 60.0));
    let mut tree = widget::Tree::empty();
    let mut size = None;
    for (index, active) in [false, true, false].into_iter().enumerate() {
        let child = text_input("", "sample")
            .id("entry")
            .on_input(std::convert::identity);
        let hint = tooltip(child, text("Hint"), tooltip::Position::Top)
            .delay(iced::time::Duration::ZERO)
            .pinned(true);
        let mut control = decorate::<String>(hint.into(), active);
        tree.diff(&mut control);
        let child = control.as_widget_mut();
        let node = child.layout(
            &mut tree,
            &renderer,
            &layout::Limits::new(Size::ZERO, bounds.size()),
        );
        assert_eq!(*size.get_or_insert(node.size()), node.size());
        let layout = Layout::new(&node);
        let mut operate = |op: &mut dyn Operation| child.operate(&mut tree, layout, &renderer, op);
        if index == 0 {
            operate(&mut operation::focusable::focus("entry".into()));
            operate(&mut operation::text_input::select_range(
                "entry".into(),
                1,
                4,
            ));
        }
        let mut focused = operation::focusable::find_focused();
        operate(&mut operation::black_box(&mut focused));
        assert!(
            matches!(focused.finish(), operation::Outcome::Some(id) if id == widget::Id::new("entry"))
        );
        let mut selection = operation::text_input::selected_text("entry".into());
        operate(&mut operation::black_box(&mut selection));
        assert!(
            matches!(selection.finish(), operation::Outcome::Some(Some(value)) if value == "amp")
        );
        let cursor = mouse::Cursor::Available(layout.bounds().center());
        assert_eq!(
            child.mouse_interaction(&tree, layout, cursor, &bounds, &renderer),
            mouse::Interaction::Text
        );
        assert!(
            child
                .overlay(&mut tree, layout, &renderer, &bounds, Vector::ZERO)
                .is_some()
        );
    }
}

#[test]
fn nonbutton_border_clips_at_device_scale_and_rebinds_on_replacement() {
    let mut renderer = test_renderer();
    let bounds = Rectangle::with_size(Size::new(64.0, 32.0));
    let clip = Rectangle {
        x: 6.0,
        width: 22.0,
        ..bounds
    };
    let viewport = Viewport::with_physical_size(Size::new(128, 64), 2.0);
    let mut tree = widget::Tree::empty();
    let mut paint = |renderer: &mut iced::Renderer, active, dark, visible: Rectangle| {
        let mut target = decorate::<()>(space().width(64).height(32).into(), active);
        tree.diff(&mut target);
        let node = target.as_widget_mut().layout(
            &mut tree,
            renderer,
            &layout::Limits::new(Size::ZERO, bounds.size()),
        );
        renderer.reset(bounds);
        target.as_widget().draw(
            &tree,
            renderer,
            &crate::fluent_theme::app_theme(dark),
            &renderer::Style::default(),
            Layout::new(&node),
            mouse::Cursor::Unavailable,
            &visible,
        );
        renderer.screenshot(&viewport, Color::WHITE)
    };
    let clear = paint(&mut renderer, false, false, bounds);
    let light = paint(&mut renderer, true, false, bounds);
    let dark = paint(&mut renderer, true, true, bounds);
    let partial = paint(&mut renderer, true, false, clip);
    assert_ne!(light, clear);
    assert_ne!(light, dark);
    assert_ne!(partial, clear);
    assert_ne!(partial, light);
    for (index, pixel) in partial.chunks_exact(4).enumerate() {
        let x = index % 128;
        let y = index / 128;
        let expected = if (12..56).contains(&x) {
            &light
        } else {
            &clear
        };
        assert_eq!(pixel, &expected[4 * index..4 * index + 4]);
        if (6..122).contains(&x) && (6..58).contains(&y) {
            assert_eq!(pixel, &clear[4 * index..4 * index + 4]);
        }
    }
    assert_eq!(
        paint(&mut renderer, true, false, Rectangle::default()),
        clear
    );
    let mut replacement = test_renderer();
    assert_eq!(paint(&mut replacement, true, false, bounds), light);
    assert_eq!(paint(&mut replacement, false, false, bounds), clear);
}

#[test]
fn narrow_bands_and_corners_fit_the_short_axis() {
    for (width, height, expected) in [
        (0.0, 24.0, (0.0, 0.0)),
        (1.0, 1.0, (0.5, 0.5)),
        (6.0, 30.0, (3.0, 2.0)),
        (30.0, 6.0, (3.0, 2.0)),
        (263.0, 46.0, (4.0, 2.0)),
    ] {
        let rect = Rectangle::with_size(Size::new(width, height));
        assert_eq!(border::dimensions(rect, 4.0, 2.0), expected);
    }
}
