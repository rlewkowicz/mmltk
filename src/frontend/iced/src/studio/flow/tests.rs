use super::*;
use crate::studio::{Attrs, element};
use crate::view::shared::transition::tests::renderer;
use iced::Rectangle;

pub(in crate::studio) fn layout(
    style: Style,
    children: Vec<Item<'static, ()>>,
    width: f32,
) -> Node {
    let mut content = view(style, children);
    let mut tree = Tree::empty();
    tree.diff(&mut content);
    let limits = Limits::new(Size::ZERO, Size::new(width, f32::INFINITY));
    content
        .as_widget_mut()
        .layout(&mut tree, &renderer(), &limits)
}

fn block(style: Style, contents: Vec<Item<'static, ()>>) -> Item<'static, ()> {
    Item::new(
        style,
        element::div(
            Attrs {
                style,
                ..Default::default()
            },
            contents,
        ),
    )
}

pub(in crate::studio) fn text(parent: Style, content: &'static str) -> Item<'static, ()> {
    let style = Style::initial(Tag::Text, &parent, false);
    styled_text(style, content)
}

fn boxes(node: &Node) -> Vec<Rectangle> {
    node.children().iter().map(Node::bounds).collect()
}

#[test]
fn flex_places_native_indicators_and_captions_after_intrinsic_sizing() {
    use crate::studio::field;

    let row = Style {
        display: Display::Flex,
        ..Style::default()
    };
    let inputs = [Tag::Checkbox, Tag::Radio].map(|tag| {
        let style = Style::initial(tag, &row, false);
        let attrs = Attrs {
            style,
            id: Some(format!("{tag:?}")),
            ..Default::default()
        };
        let input = match tag {
            Tag::Checkbox => field::checkbox(attrs, "Save".into(), true, |_| ()),
            Tag::Radio => field::radio_input(attrs, "View", false, ()),
            _ => unreachable!(),
        };
        Item::new(style, input)
    });
    let node = layout(row, inputs.into(), 320.0);
    for input in node.children() {
        let parts = boxes(input);
        assert!(parts[0].width > 0.0 && parts[1].width > 0.0);
        assert!(parts[1].x >= parts[0].x + parts[0].width);
        assert!(input.size().height >= parts[0].height);
    }
}

#[test]
fn percentage_and_auto_width_use_different_containing_edges() {
    let padded = Style {
        height: Length::Fixed(17.0),
        padding: [2.0, 4.0, 2.0, 4.0],
        margin: [0.0, 3.0, 0.0, 5.0],
        ..Style::default()
    };
    for width in [134.0, 413.0] {
        let auto = block(padded, vec![]);
        let full = block(
            Style {
                width: Length::Fill,
                ..padded
            },
            vec![],
        );
        let border = block(
            Style {
                width: Length::Fill,
                border_box: true,
                ..padded
            },
            vec![],
        );
        let minimum = block(
            Style {
                min_width: width,
                ..padded
            },
            vec![],
        );
        let node = layout(Style::default(), vec![auto, full, border, minimum], width);
        let rects = boxes(&node);
        assert_eq!(rects[0].width, width - 8.0);
        assert_eq!(rects[1].width, width + 8.0);
        assert_eq!(rects[2].width, width);
        assert_eq!(rects[3].width, width + 8.0);
        assert!(rects.iter().all(|rect| rect.x == 5.0));
        assert_eq!(node.size(), Size::new(width, 3.0 * 21.0 + 17.0));
    }
}

#[test]
fn flex_deficit_scales_inner_bases_and_clamps_empty_content_at_zero() {
    let row = Style {
        display: Display::Flex,
        gap: 4.0,
        ..Style::default()
    };
    let item = |basis, shrink, padding| {
        block(
            Style {
                basis: Length::Fixed(basis),
                shrink,
                min_width: 0.0,
                padding: [0., padding, 0., padding],
                ..Style::default()
            },
            vec![],
        )
    };
    // Inner bases 100 + 80 lose 39 in the ratio 100 : 160.
    let a = item(100., 1., 10.);
    let b = item(80., 2., 5.);
    let result = boxes(&layout(row, vec![a, b], 175.));
    assert_eq!(result[0].width, 105.);
    assert_eq!(result[1].width, 66.);
    assert_eq!(result[1].x, 109.);

    let full = block(
        Style {
            width: Length::Fill,
            padding: [7.; 4],
            shrink: 0.,
            ..Style::default()
        },
        vec![],
    );
    let empty = block(
        Style {
            width: Length::Fixed(24.),
            ..Style::default()
        },
        vec![],
    );
    let rects = boxes(&layout(row, vec![full, empty], 180.));
    assert_eq!(
        (rects[0].width, rects[1].x, rects[1].width),
        (194., 198., 0.)
    );
}

#[test]
fn wrapped_lines_keep_axis_gaps_and_skip_collapsed_whitespace() {
    let parent = Style {
        display: Display::Flex,
        wrap: true,
        row_gap: Some(6.),
        column_gap: Some(10.),
        align_center: true,
        justify_center: true,
        ..Style::default()
    };
    let item = |w, h| {
        block(
            Style {
                width: Length::Fixed(w),
                height: Length::Fixed(h),
                ..Style::default()
            },
            vec![],
        )
    };
    let children = vec![
        item(90., 20.),
        text(parent, " "),
        item(80., 38.),
        item(80., 18.),
    ];
    let node = layout(parent, children, 220.);
    let rects = boxes(&node);
    assert_eq!(node.size().height, 38. + 6. + 18.);
    assert_eq!(rects[0].x, 20.);
    assert_eq!(rects[0].y, 9.);
    assert_eq!(rects[1].width, 0.);
    assert_eq!(rects[2].x - rects[0].x - rects[0].width, 10.);
    assert_eq!(rects[3].y, 44.);
    assert_eq!(rects[3].x, 70.);
}

#[test]
fn first_line_alignment_and_minimums_come_from_block_contents() {
    let row = Style {
        display: Display::Flex,
        baseline: true,
        gap: 8.,
        ..Style::default()
    };
    let small = Style {
        font_size: 13.,
        padding: [2.; 4],
        ..Style::default()
    };
    let large = Style {
        font_size: 21.,
        ..Style::default()
    };
    let label = |s| block(s, vec![text(s, "Hello")]);
    let rects = boxes(&layout(row, vec![label(small), label(large)], 182.));
    assert_eq!(
        rects[0].y + 2. + metrics(small).baseline,
        rects[1].y + metrics(large).baseline
    );
    let style = Style {
        grow: 1.,
        basis: Length::Fixed(0.),
        ..Style::default()
    };
    let item = |s| block(style, vec![text(style, s)]);
    let long = "terminology";
    let minimum = typography::advance(long, style.font().unwrap(), style.font_size);
    let widths = boxes(&layout(
        row,
        vec![item("Long terminology should wrap"), item("Item")],
        180.,
    ));
    assert!((widths[0].width - minimum).abs() < 0.017);
    assert!((widths[1].width - (172. - minimum)).abs() < 0.017);
}

#[test]
fn nested_grid_chooses_tracks_from_its_available_width() {
    let grid = Style {
        display: Display::Grid,
        ..Style::default()
    };
    let responsive = Style {
        columns: 3,
        breakpoint: 180.,
        ..grid
    };
    let cell = Style {
        min_width: 50.,
        height: Length::Fixed(20.),
        ..Style::default()
    };
    for (width, rows) in [(95., 3.), (179., 3.), (180., 1.), (240., 1.)] {
        let cells = (0..3).map(|_| block(cell, vec![])).collect();
        let nested = block(responsive, cells);
        let frame = layout(grid, vec![nested], width);
        assert_eq!(frame.children()[0].size(), Size::new(width, rows * 20.));
    }
}

#[test]
fn auto_fill_includes_the_gutter_and_keeps_empty_tracks() {
    let grid = Style {
        display: Display::Grid,
        auto_fill: 90.,
        column_gap: Some(4.),
        ..Style::default()
    };
    let cell = Style {
        height: Length::Fixed(20.),
        ..Style::default()
    };
    for (width, count) in [
        (180., 1),
        (184., 2),
        (277., 2),
        (278., 3),
        (372., 4),
        (600., 6),
        (4000., 32),
    ] {
        let cells = (0..5).map(|_| block(cell, vec![])).collect();
        let frame = layout(grid, cells, width);
        let first = &frame.children()[0];
        near(first.size().width, (width + 4.) / count as f32 - 4.);
        near(frame.size().height, 5_usize.div_ceil(count) as f32 * 20.);
    }
}

fn styled_text(style: Style, content: &'static str) -> Item<'static, ()> {
    let span = element::span(
        Attrs {
            style,
            ..Default::default()
        },
        content.into(),
    );
    Item::text(style, content.into(), span)
}

fn button(style: Style, content: &'static str) -> Item<'static, ()> {
    Item::new(
        style,
        element::button(
            Attrs {
                style,
                ..Default::default()
            },
            vec![text(style, content)],
        ),
    )
}

fn near(actual: f32, expected: f32) {
    assert!(
        (actual - expected).abs() < typography::APP_UNIT * 0.5,
        "{actual} ≠ {expected}"
    );
}

#[test]
fn anonymous_text_uses_one_track_across_substitutions() {
    for (display, width, x, y, height) in [
        (Display::Block, 92., 20.366667, 19., 42.),
        (Display::Flex, 105., 0., 25., 48.),
        (Display::Flex, 180., 111.01667, 0., 23.),
        (Display::Grid, 161., 85., 0., 38.),
    ] {
        let parent = Style {
            display,
            wrap: true,
            columns: 2,
            gap: 6.,
            column_gap: Some(9.),
            ..Style::default()
        };
        let mut parts: Vec<_> = ["Epoch ", "", "2", " / ", "15"]
            .map(|value| text(parent, value))
            .into();
        parts.push(button(Style::initial(Tag::Button, &parent, false), "Go"));
        let node = layout(parent, parts, width);
        let rects = boxes(&node);
        assert_eq!(rects.len(), 6);
        near(rects[5].x, x);
        near(rects[5].y, y);
        near(node.size().height, height);
        assert_eq!(rects[1].size(), Size::ZERO);
        if display == Display::Grid {
            near(rects[2].x, 55.91667);
            assert_eq!(rects[3].position(), Point::new(0., 19.));
        }
    }
}

#[test]
fn anonymous_text_preserves_bidi_breaks_and_distinct_element_boxes() {
    let grid = Style {
        display: Display::Grid,
        columns: 2,
        gap: 6.,
        column_gap: Some(9.),
        ..Style::default()
    };
    let span = Style::initial(Tag::Span, &grid, false);
    let go = Style::initial(Tag::Button, &grid, false);
    let parts = vec![
        text(grid, "a "),
        text(grid, "b"),
        styled_text(span, "C"),
        text(grid, "\t \n"),
        styled_text(span, "D"),
        button(go, "Go"),
    ];
    let rects = boxes(&layout(grid, parts, 161.));
    assert_eq!(rects[2].position(), Point::new(85., 0.));
    assert_eq!(rects[3].size(), Size::ZERO);
    assert_eq!(rects[4].position(), Point::new(0., 25.));
    assert_eq!(rects[5].position(), Point::new(85., 25.));
    let nowrap = Style {
        nowrap: true,
        ..grid
    };
    let parts = vec![
        text(nowrap, "Époch\u{a0}"),
        text(nowrap, "2 / 15"),
        button(go, "Go"),
    ];
    let rects = boxes(&layout(nowrap, parts, 161.));
    near(rects[2].x, 111.01667);
    let row = Style {
        display: Display::Flex,
        ..grid
    };
    let parts = ["A ", "אב", " ", "גד", " B"].map(|value| text(row, value));
    let rects = boxes(&layout(row, parts.into(), 195.));
    near(rects[3].x, 16.63333);
    near(rects[1].x, 37.05);
}

#[test]
fn line_endings_separate_inline_text_without_extra_boxes() {
    let span = Style::root(Tag::Span, false);
    for (display, width, x, y) in [
        (Display::Block, 136., 37.96666, 0.),
        (Display::Block, 64., 0., 19.),
        (Display::Flex, 136., 32.88333, 0.),
        (Display::Grid, 136., 68., 0.),
    ] {
        let parent = Style {
            display,
            columns: 2,
            ..Style::default()
        };
        let children = vec![
            styled_text(span, "One"),
            styled_text(span, "two").preceded_by_space(),
        ];
        let rects = boxes(&layout(parent, children, width));
        assert_eq!(rects.len(), 2);
        near(rects[1].x, x);
        near(rects[1].y, y);
    }
}

#[test]
fn inline_margin_edges_do_not_repeat_at_soft_wraps() {
    let style = Style {
        margin: [0., 14., 0., 9.],
        ..Style::root(Tag::Span, false)
    };
    let row = Style::default();
    let node = layout(
        row,
        vec![styled_text(style, "One two three four"), text(row, "!")],
        90.,
    );
    near(node.size().height, 57.);
    near(node.children()[0].size().width, 76.73333);
    near(node.children()[1].bounds().x, 47.5);
    let following = Style {
        margin: [0., 0., 0., 9.],
        ..style
    };
    let node = layout(row, vec![text(row, "A"), styled_text(following, "V")], 192.);
    near(node.children()[1].bounds().x, 20.55);
}

#[test]
fn button_baselines_follow_centered_lines() {
    for (height, caption, inline, flex) in [
        (72., "Go", 25.5, 25.5),
        (106., "One two three four", 68., 17.),
        (26., "One two three four", 52., 1.),
        (64., "", 46., 49.),
    ] {
        for (display, y) in [(Display::Block, inline), (Display::Flex, flex)] {
            let parent = Style {
                display,
                baseline: true,
                ..Style::default()
            };
            let style = Style {
                width: Length::Fixed(58.),
                height: Length::Fixed(height),
                ..Style::initial(Tag::Button, &parent, false)
            };
            let node = layout(
                parent,
                vec![text(parent, "A"), button(style, caption), text(parent, "B")],
                240.,
            );
            near(node.children()[0].bounds().y, y);
            near(node.children()[2].bounds().y, y);
        }
    }
}

#[test]
fn centered_label_hits_only_visible_fragments_within_the_inline_margins() {
    use crate::studio::label;
    use crate::view::shared::transition::tests::{InputHarness, pointer_event};
    use iced::advanced::mouse;
    let row = Style {
        width: Length::Fixed(96.),
        text_center: true,
        ..Style::default()
    };
    let style = Style {
        margin: [7., 11., 5., 9.],
        ..Style::initial(Tag::Label, &row, false)
    };
    let words = "One two three four five six";
    let label = label::view(
        Attrs {
            style,
            ..Default::default()
        },
        words.into(),
        "target".into(),
    );
    let caption = Item::text(style, words.into(), label);
    let group = element::div(
        Attrs {
            style: row,
            ..Default::default()
        },
        vec![caption],
    );
    let target = iced::widget::checkbox(false).on_toggle(|value| value);
    let target = label::target(target.into(), "target".into(), false);
    let renderer = renderer();
    let mut ui = InputHarness::new(iced::widget::column![group, target].into(), &renderer);
    for (x, y, hit) in [
        (11., 9., false),
        (21., 9., true),
        (11., 28., true),
        (17., 47., true),
        (76., 47., false),
    ] {
        let point = Point::new(x, y);
        let cursor = mouse::Cursor::Available(point);
        assert!(
            ui.send(pointer_event(true, false, point), cursor)
                .is_empty()
        );
        assert_eq!(
            ui.send(pointer_event(false, false, point), cursor),
            if hit { vec![true] } else { vec![] },
            "{point:?}"
        );
    }
}

#[test]
fn overflow_controls_flex_and_grid_intrinsic_minima() {
    use taffy::Overflow::{Clip, Hidden, Scroll, Visible};
    for display in [Display::Flex, Display::Grid] {
        let parent = Style {
            display,
            ..Style::default()
        };
        for (x, y, computed, expected) in [
            (Visible, Visible, (Visible, Visible), 180.),
            (Clip, Clip, (Clip, Clip), 180.),
            (Clip, Visible, (Clip, Visible), 180.),
            (Hidden, Hidden, (Hidden, Hidden), 100.),
            (Clip, Scroll, (Hidden, Scroll), 100.),
            (Scroll, Clip, (Scroll, Hidden), 100.),
            (Visible, Scroll, (Scroll, Scroll), 100.),
        ] {
            let style = Style {
                overflow_x: x,
                overflow_y: y,
                ..Style::default()
            };
            let axes = style.track_overflow();
            assert_eq!((axes.x, axes.y), computed);
            let wide = Style {
                width: Length::Fixed(180.),
                height: Length::Fixed(92.),
                ..Style::default()
            };
            let row = layout(parent, vec![block(style, vec![block(wide, vec![])])], 100.);
            assert_eq!(boxes(&row)[0].width, expected, "{display:?} {x:?} {y:?}");
        }
    }
}

#[test]
fn percentages_follow_used_content_after_parent_shrink_and_clamps() {
    let renderer = renderer();
    let area = Size::new(120., 80.);
    let limits = Limits::new(area, area);
    let base = Style {
        width: Length::Fixed(240.),
        height: Length::Fixed(160.),
        min_width: 0.,
        min_height: 0.,
        ..Style::default()
    };
    let relative = |fraction, w, h| Style {
        width: Length::Fixed(w),
        height: Length::Fixed(h),
        width_fraction: fraction,
        height_fraction: fraction,
        ..Style::default()
    };
    // A 240 by 160 parent is flexed into 120 by 80 in either direction.
    // Both percentages refer to the assigned content box at their own depth.
    for (parent, row, column) in [
        (base, (60., 80.), (120., 40.)),
        (
            Style {
                padding: [10.; 4],
                border_box: true,
                ..base
            },
            (50., 70.),
            (110., 30.),
        ),
        (
            Style {
                padding: [10.; 4],
                ..base
            },
            (50., 80.),
            (120., 30.),
        ),
        (
            Style {
                max_width: 90.,
                max_height: 50.,
                ..base
            },
            (45., 25.),
            (45., 25.),
        ),
        (
            Style {
                display: Display::Flex,
                stretch: false,
                ..base
            },
            (60., 80.),
            (120., 40.),
        ),
        (
            Style {
                min_width: 135.,
                min_height: 95.,
                ..base
            },
            (67.5, 80.),
            (120., 47.5),
        ),
    ] {
        for (horizontal, (w, h)) in [(true, row), (false, column)] {
            let root = Style {
                display: Display::Flex,
                horizontal,
                ..Style::default()
            };
            let quarter = block(relative(0.25, 30., 20.), vec![]);
            let half = block(relative(0.5, 120., 80.), vec![quarter]);
            let mut panel = view(root, vec![block(parent, vec![half])]);
            let mut tree = Tree::new(&panel);
            tree.diff(&mut panel);
            let node = panel.as_widget_mut().layout(&mut tree, &renderer, &limits);
            let card = &node.children()[0];
            let child = &card.children()[0].children()[0];
            let grandchild = &child.children()[0].children()[0];
            assert_eq!(
                child.size(),
                Size::new(w, h),
                "parent {:?}, row {horizontal}",
                card.size()
            );
            assert_eq!(grandchild.size(), Size::new(w / 4., h / 4.));
        }
    }
}

#[test]
fn passive_decoration_without_display_reserves_no_track_or_gap() {
    let hidden = Style {
        display: Display::None,
        width: Length::Fixed(40.),
        ..Style::default()
    };
    let left = Style {
        width: Length::Fixed(22.),
        height: Length::Fixed(8.),
        ..Style::default()
    };
    let right = Style {
        grow: 1.,
        height: Length::Fixed(8.),
        ..Style::default()
    };
    let row = Style {
        display: Display::Flex,
        gap: 6.,
        ..Style::default()
    };
    let node = layout(
        row,
        vec![
            block(left, vec![]),
            block(hidden, vec![]),
            block(right, vec![]),
        ],
        128.,
    );
    let positions = boxes(&node);
    assert_eq!(positions[1].width, 0.);
    assert_eq!(positions[2].x, 28.);
    assert_eq!(positions[2].width, 100.);
}
