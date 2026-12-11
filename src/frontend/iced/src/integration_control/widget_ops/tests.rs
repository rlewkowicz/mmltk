use crate::integration_control::widget_ops::{
    AnnotationReveal, ControlBounds, contains_rectangle, reveal_axis,
};
use iced::Rectangle;
#[test]
fn measured_reveal_handles_both_edges_visible_and_oversized_controls() {
    assert_eq!(reveal_axis(120.0, 40.0, 100.0, 200.0), 0.0);
    assert_eq!(reveal_axis(80.0, 40.0, 100.0, 200.0), -21.0);
    assert_eq!(reveal_axis(280.0, 40.0, 100.0, 200.0), 21.0);
    assert_eq!(reveal_axis(120.0, 400.0, 100.0, 200.0), 20.0);
    assert_eq!(reveal_axis(100.0, 200.0, 100.0, 200.0), 0.0);
    assert_eq!(reveal_axis(500.0, 0.0, 100.0, 200.0), 0.0);
    assert_eq!(reveal_axis(500.0, 40.0, 100.0, 0.0), 0.0);
    for start in [30.2, 2598.2] {
        let offset = reveal_axis(start, 46.4, 52.0, 771.3).round();
        assert!(start - offset >= 52.0);
        assert!(start - offset + 46.4 <= 823.3);
    }
}

#[test]
fn annotation_reveal_proves_subregions_without_rescaling_full_geometry() {
    let full = Rectangle {
        x: -100.0,
        y: -200.0,
        width: 1000.0,
        height: 1600.0,
    };
    let viewport = Rectangle {
        x: 0.0,
        y: 50.0,
        width: 700.0,
        height: 500.0,
    };
    let measured = ControlBounds {
        target: full,
        root: viewport,
        ancestors: Vec::new(),
    };
    let visible = measured.visible().unwrap();
    assert_eq!(visible, viewport);
    assert!(!contains_rectangle(
        visible,
        measured.requested(AnnotationReveal::Control).unwrap()
    ));
    let detail = ControlBounds {
        target: Rectangle {
            y: viewport.y,
            x: viewport.x,
            width: viewport.width,
            height: viewport.height * 3.0,
        },
        ..measured.clone()
    };
    assert!(!contains_rectangle(
        viewport,
        detail.requested(AnnotationReveal::Control).unwrap()
    ));
    assert!(contains_rectangle(
        viewport,
        detail.requested(AnnotationReveal::Geometry).unwrap()
    ));
    assert_eq!(detail.target.width, viewport.width);
    let request = AnnotationReveal::Source {
        extent: [1000.0, 1600.0],
        region: Rectangle {
            x: 250.0,
            y: 300.0,
            width: 10.0,
            height: 20.0,
        },
        margin: 2.0,
    };
    let requested = measured.requested(request).unwrap();
    assert_eq!(
        requested,
        Rectangle {
            x: 148.0,
            y: 98.0,
            width: 14.0,
            height: 24.0
        }
    );
    assert!(contains_rectangle(visible, requested));
    assert_eq!(measured.target, full);
    let trailing = ControlBounds {
        target: Rectangle { y: 400.0, ..full },
        ..measured.clone()
    };
    assert!(!contains_rectangle(
        viewport,
        trailing.requested(request).unwrap()
    ));
    let clamped = ControlBounds {
        target: Rectangle {
            x: 650.0,
            width: 100.0,
            ..full
        },
        ..measured.clone()
    };
    assert!(!contains_rectangle(
        clamped.visible().unwrap(),
        clamped.target
    ));
    let missing = ControlBounds {
        root: Rectangle::default(),
        ..measured.clone()
    };
    assert!(missing.visible().is_none());
    assert!(missing.requested(request).is_none());
    let zero_sized = ControlBounds {
        target: Rectangle::default(),
        ..measured.clone()
    };
    assert!(zero_sized.visible().is_none());
    assert!(zero_sized.requested(request).is_none());
}

#[test]
fn primary_action_measurement_uses_nested_scroll_coordinates_and_outer_frame() {
    use super::FindControl;
    use iced::Vector;
    use iced::advanced::widget::operation::{Outcome, Scrollable};
    use iced::advanced::widget::{Id, Operation};
    use iced::widget::operation::{AbsoluteOffset, RelativeOffset};
    struct Scroll;
    impl Scrollable for Scroll {
        fn snap_to(&mut self, _: RelativeOffset<Option<f32>>) {}
        fn scroll_to(&mut self, _: AbsoluteOffset<Option<f32>>) {}
        fn scroll_by(&mut self, _: AbsoluteOffset, _: Rectangle, _: Rectangle) {}
    }
    let outer = Rectangle {
        x: 450.0,
        y: 800.0,
        width: 202.0,
        height: 48.0,
    };
    for (horizontal_offset, vertical_offset, visible) in [
        (0.0, 0.0, false),
        (0.0, 600.0, false), // Right edge remains clipped until horizontal reveal.
        (300.0, 0.0, false),
        (300.0, 600.0, true),
        (300.0, 480.0, false), // Only part of the bottom perimeter is visible.
        (300.0, 600.0, true),
    ] {
        let id = Id::from("train.primary");
        let mut find = FindControl::new(id.clone());
        let horizontal = Rectangle {
            x: 0.0,
            y: 0.0,
            width: 500.0,
            height: 400.0,
        };
        let page = Rectangle {
            x: 0.0,
            y: 52.0,
            width: 1020.0,
            height: 300.0,
        };
        find.container(None, horizontal);
        assert!(matches!(find.finish(), Outcome::Some(None)));
        find.scrollable(
            Some(&Id::from(crate::view::HORIZONTAL_SCROLL_ID)),
            horizontal,
            horizontal,
            Vector::new(horizontal_offset, 0.0),
            &mut Scroll,
        );
        find.traverse(&mut |operation| {
            operation.scrollable(
                Some(&Id::from(crate::view::PAGE_SCROLL_ID)),
                page,
                page,
                Vector::new(0.0, vertical_offset),
                &mut Scroll,
            );
            operation.traverse(&mut |operation| operation.container(Some(&id), outer));
        });
        let Outcome::Some(Some(measured)) = find.finish() else {
            panic!("measurement missing")
        };
        assert_eq!(
            measured.target,
            Rectangle {
                x: outer.x - horizontal_offset,
                y: outer.y - vertical_offset,
                ..outer
            }
        );
        assert_eq!(measured.root, horizontal);
        assert_eq!(measured.ancestors.len(), 2);
        assert_eq!(
            measured.ancestors[0].id,
            Some(Id::new(crate::view::HORIZONTAL_SCROLL_ID))
        );
        assert_eq!(
            measured.ancestors[1].id,
            Some(Id::new(crate::view::PAGE_SCROLL_ID))
        );
        assert_eq!(
            measured.named_clip(crate::view::PAGE_SCROLL_ID).unwrap(),
            page - Vector::new(horizontal_offset, 0.0)
        );
        assert_eq!(
            measured
                .named_clip(crate::view::HORIZONTAL_SCROLL_ID)
                .unwrap(),
            horizontal
        );
        let inner = Rectangle {
            x: measured.target.x + 1.0,
            y: measured.target.y + 1.0,
            width: measured.target.width - 2.0,
            height: measured.target.height - 2.0,
        };
        assert_eq!(inner.height, 46.0);
        assert_eq!(measured.target.height, 48.0);
        assert_eq!(
            measured
                .viewport()
                .is_some_and(|viewport| contains_rectangle(viewport, inner)),
            visible
        );
        // A sibling must not inherit either scroller's translation.
        find.container(Some(&id), outer);
        assert!(
            matches!(find.finish(), Outcome::Some(Some(sibling)) if sibling.target == outer && sibling.ancestors.is_empty() && sibling.visible().is_none())
        );
    }

    let root = Rectangle::with_size(iced::Size::new(200.0, 180.0));
    let id = Id::new("foreground target");
    for (clip_y, expected_height) in [(160.0, Some(20.0)), (180.0, None)] {
        // An anonymous scrollable can cover some or all of a present target.
        let clip = Rectangle {
            y: clip_y,
            height: 40.0,
            ..root
        };
        let target = Rectangle {
            y: clip_y - 20.0,
            ..clip
        };
        let mut find = FindControl::new(id.clone());
        find.container(None, root);
        find.scrollable(None, clip, target, Vector::new(0.0, 15.0), &mut Scroll);
        find.traverse(&mut |op| op.container(Some(&id), target + Vector::new(0.0, 15.0)));
        let Outcome::Some(Some(found)) = find.finish() else {
            panic!("clipped target missing")
        };
        assert_eq!(found.target, target);
        assert!(target.intersects(&root));
        assert_eq!(found.ancestors.len(), 1);
        assert_eq!(found.ancestors[0].id, None);
        assert_eq!(found.ancestors[0].bounds, clip);
        assert_eq!(found.viewport().map(|r| r.height), expected_height);
        assert_eq!(found.visible().map(|r| r.height), expected_height);
        assert_eq!(found.requested(AnnotationReveal::Control), Some(target));
    }
    let mut find = FindControl::new(id.clone());
    find.container(None, root);
    let target = Rectangle {
        x: 40.0,
        y: 20.0,
        width: 50.0,
        height: 30.0,
    };
    find.traverse(&mut |op| op.container(Some(&id), target));
    let Outcome::Some(Some(found)) = find.finish() else {
        panic!("root target missing")
    };
    assert!(found.ancestors.is_empty());
    assert_eq!(found.viewport(), Some(root));
    assert_eq!(found.visible(), Some(target));
}

#[test]
fn full_cell_activation_and_keyboard_focus_survive_grid_reflow() {
    use crate::fluent_theme::Element;
    use crate::view::shared::controls;
    use iced::advanced::{Layout, Shell, layout, mouse, renderer::Headless, widget};
    use iced::{Event, Point, Size, keyboard};

    let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
        Default::default(),
        Some("wgpu"),
    ))
    .expect("cell input requires the container renderer");
    let view = |enabled| -> Element<'static, bool> {
        controls::grid(110.0, 2)
            .push(
                controls::action_cell(
                    "Select a model with a long display name that wraps",
                    Some(false),
                )
                .id("select"),
            )
            .push(
                controls::toggle_cell("Mask labels", false, enabled, |checked| checked)
                    .id("labels"),
            )
            .into()
    };
    let mut element = view(true);
    let mut tree = widget::Tree::new(&element);
    let mut messages = Vec::new();
    let key = |key: keyboard::Key, code, modifiers| {
        Event::Keyboard(keyboard::Event::KeyPressed {
            modified_key: key.clone(),
            key,
            physical_key: keyboard::key::Physical::Code(code),
            location: keyboard::Location::Standard,
            modifiers,
            text: None,
            repeat: false,
        })
    };
    let down = || Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left));
    let up = || Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left));
    for (width, enabled) in [(420.0, true), (190.0, true), (190.0, false)] {
        element = view(enabled);
        tree.diff(&mut element);
        let size = Size::new(width, 300.0);
        let node = element.as_widget_mut().layout(
            &mut tree,
            &renderer,
            &layout::Limits::new(Size::ZERO, size),
        );
        let layout = Layout::new(&node);
        let first = layout.child(0).bounds();
        let second = layout.child(1).bounds();
        let label = layout.child(1).child(0).child(1).bounds();
        let edge = Point::new(
            second.x + second.width - 2.0,
            second.y + second.height - 2.0,
        );
        let start = Point::new(label.x + 1.0, label.center_y());
        let end = Point::new(label.x + label.width - 0.5, label.center_y());
        let mut send = |event, position| {
            let mut shell = Shell::new(
                &iced::window::Headless,
                iced_runtime::core::shell::Waker::new(|| {}),
                &mut messages,
            );
            element.as_widget_mut().update(
                &mut tree,
                &event,
                layout,
                mouse::Cursor::Available(position),
                &renderer,
                &mut shell,
                &Rectangle::with_size(size),
            );
            shell
                .clipboard_mut()
                .write
                .take()
                .map(|request| request.content)
        };
        if width > 200.0 {
            assert_eq!(first.y, second.y);
            assert_eq!(first.size(), second.size());
            assert_eq!(second.x + second.width, width);
            send(down(), edge);
            send(up(), edge);
            assert_eq!(messages, [true]);
            continue;
        }
        assert_eq!(second.width, width);
        assert!(second.y >= first.y + first.height);
        for (name, code) in [
            (keyboard::key::Named::Enter, keyboard::key::Code::Enter),
            (keyboard::key::Named::Space, keyboard::key::Code::Space),
        ] {
            send(
                key(keyboard::Key::Named(name), code, keyboard::Modifiers::NONE),
                edge,
            );
        }
        // Single-click the actual text, then select its first word by double click.
        for _ in 0..2 {
            send(down(), start);
            send(up(), start);
        }
        let copy = || {
            key(
                keyboard::Key::Character("c".into()),
                keyboard::key::Code::KeyC,
                keyboard::Modifiers::CTRL,
            )
        };
        assert_eq!(
            send(copy(), start),
            Some(iced::clipboard::Content::Text("Mask".into()))
        );
        send(down(), end);
        send(
            Event::Mouse(mouse::Event::CursorMoved { position: start }),
            start,
        );
        send(up(), start);
        assert_eq!(
            send(copy(), start),
            Some(iced::clipboard::Content::Text("Mask labels".into()))
        );
        send(
            Event::Touch(iced::touch::Event::FingerPressed {
                id: iced::touch::Finger(0),
                position: edge,
            }),
            edge,
        );
        // Pointer click, Enter, Space, plain label click, and touch press toggle
        // once each. Drag/word selection and every disabled activation stay local.
        if !enabled {
            send(
                Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Right)),
                start,
            );
            assert!(
                element
                    .as_widget_mut()
                    .overlay(
                        &mut tree,
                        layout,
                        &renderer,
                        &Rectangle::with_size(size),
                        iced::Vector::ZERO
                    )
                    .is_some()
            );
        }
        assert_eq!(messages, [true; 5]);
    }
}
