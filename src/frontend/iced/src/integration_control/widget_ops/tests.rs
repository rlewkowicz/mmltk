use crate::integration_control::widget_ops::{
    AnnotationReveal, ControlBounds, contains_rectangle, reveal_axis,
};
use iced::Rectangle;

#[test]
fn scaled_scroll_end_exposes_the_complete_row_and_its_clickable_marker() {
    use super::FindControl;
    use crate::view::shared::transition::tests::{InputHarness, pointer_event, renderer};
    use iced::advanced::widget::{Id, Operation, operation};
    use iced::advanced::{Renderer as _, mouse};
    use iced::widget::{checkbox, container, scrollable};
    let mut renderer = renderer();
    for scale in [1.0, 1.25, 1.5, 2.0] {
        renderer.hint(scale);
        let checkbox = checkbox(false)
            .id("choice")
            .focusable()
            .size(13.75)
            .padding(4)
            .label("Option")
            .on_toggle(|checked| checked);
        let view = scrollable(container(checkbox).align_right(240.35).align_bottom(230.4))
            .direction(scrollable::Direction::Both {
                horizontal: Default::default(),
                vertical: Default::default(),
            })
            .width(180)
            .height(100)
            .id("pane");
        let mut harness = InputHarness::new(view.into(), &renderer);
        harness.operate(&mut operation::scrollable::snap_to(
            Id::new("pane"),
            iced::widget::operation::RelativeOffset::END.into(),
        ));
        let mut find = FindControl::new(Id::new("choice"));
        harness.operate(&mut operation::black_box(&mut find));
        let operation::Outcome::Some(Some(bounds)) = find.finish() else {
            panic!("missing checkbox");
        };
        let clip = bounds.viewport().unwrap();
        let row = bounds.target;
        assert!((row.x + row.width - clip.x - clip.width).abs() < 0.001);
        assert!((row.y + row.height - clip.y - clip.height).abs() < 0.001);
        let Some(operation::InputArea::Indicator { marker, label }) = bounds.input_area else {
            panic!("missing indicator");
        };
        assert!(contains_rectangle(row, marker) && contains_rectangle(row, label));
        assert_eq!(marker.width, 13.75);
        assert!(marker.x > row.x && marker.x + marker.width < label.x);
        let point = marker.center();
        let cursor = mouse::Cursor::Available(point);
        assert!(
            harness
                .send(pointer_event(true, false, point), cursor)
                .is_empty()
        );
        assert_eq!(
            harness.send(pointer_event(false, false, point), cursor),
            [true]
        );
    }
}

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
        input_area: None,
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
