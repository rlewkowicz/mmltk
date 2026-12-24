#[test]
fn local_image_pixels_follow_the_source_and_renderer_at_intrinsic_and_constrained_sizes() {
    use super::{Attrs, ImageAsset, img};
    use crate::view::shared::transition::tests::renderer as test_renderer;
    use iced::advanced::{Layout, Renderer as _, layout, mouse, renderer, widget};
    use iced::widget::shader::Viewport;
    use iced::{Color, Rectangle, Size};

    let original = ImageAsset {
        slot: 3,
        size: Size::new(2, 2),
        pixels: &[255, 0, 0, 255, 0, 0, 0, 0, 0, 0, 128, 128, 0, 255, 0, 255],
    };
    static BLUE: [[u8; 4]; 8] = [[19, 87, 155, 255]; 8];
    let replacement = ImageAsset {
        slot: 0,
        size: Size::new(4, 2),
        pixels: BLUE.as_flattened(),
    };
    let mut tree = widget::Tree::empty();
    let viewport = Viewport::with_physical_size(Size::new(2, 2), 1.0);
    let bounds = Rectangle::with_size(viewport.logical_size());
    let mut paint = |renderer: &mut iced::Renderer, asset, available, expected| {
        let mut element = img(Attrs::<()>::default(), asset);
        tree.diff(&mut element);
        let node = element.as_widget_mut().layout(
            &mut tree,
            renderer,
            &layout::Limits::new(Size::ZERO, available),
        );
        assert_eq!(node.size(), expected);
        renderer.reset(bounds);
        element.as_widget().draw(
            &tree,
            renderer,
            &crate::fluent_theme::app_theme(false),
            &renderer::Style::default(),
            Layout::new(&node),
            mouse::Cursor::Unavailable,
            &bounds,
        );
        renderer.screenshot(&viewport, Color::WHITE)
    };
    let intrinsic = bounds.size();
    let expected = [
        255, 0, 0, 255, 255, 255, 255, 255, 127, 127, 255, 255, 0, 255, 0, 255,
    ];
    let mut renderer = test_renderer();
    assert_eq!(
        paint(&mut renderer, original, Size::INFINITE, intrinsic),
        expected
    );
    let fitted = paint(&mut renderer, replacement, intrinsic, Size::new(2., 1.));
    assert_eq!(&fitted[..8], [19, 87, 155, 255].repeat(2));
    assert_eq!(&fitted[8..], [255; 8]);
    assert_eq!(
        paint(&mut renderer, original, intrinsic, intrinsic),
        expected
    );
    assert_eq!(
        paint(&mut test_renderer(), original, intrinsic, intrinsic),
        expected
    );
}

#[test]
fn icon_names_follow_the_target_while_replacement_restarts_hover() {
    use super::{Attrs, Icon, Length, Style, button_child, img};
    use crate::view::shared::tooltip;
    use crate::view::shared::transition::tests::{InputHarness, pointer_event, renderer};
    use iced::advanced::{mouse, widget};
    use iced::time::{Duration, Instant};
    use iced::{Event, Point, Rectangle, window};
    use widget::operation::Field;

    #[derive(Default)]
    struct Names {
        controls: Vec<(widget::Id, String)>,
        painted: Vec<String>,
    }
    impl widget::Operation for Names {
        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
            visit(self);
        }
        fn field(&mut self, id: Option<&widget::Id>, _: Rectangle, field: Field<'_>) {
            if let (Some(id), Field::AccessibleName(name)) = (id, field) {
                self.controls.push((id.clone(), name.into()));
            }
        }
        fn text(&mut self, _: Option<&widget::Id>, _: Rectangle, text: &str) {
            self.painted.push(text.into());
        }
    }
    let renderer = renderer();
    let mut ui = crate::view::settings::installed_settings_model()
        .draft
        .unwrap()
        .ui;
    let tool = |ui: &crate::generated::UiSettingsState,
                id: &'static str,
                label: &'static str,
                enabled: bool| {
        let _scope = tooltip::appearance(Some(ui));
        let glyph = img(
            Attrs {
                disabled: !enabled,
                ..Attrs::default()
            },
            Icon::Undo,
        );
        button_child(
            Attrs {
                id: Some(id.into()),
                title: Some(label.into()),
                accessible_name: Some(label.into()),
                press: enabled.then_some(true),
                style: Style {
                    tooltip: crate::studio::style::Tooltip {
                        wrap_anywhere: true,
                        ..Default::default()
                    },
                    width: Length::Fixed(36.0),
                    height: Length::Fixed(36.0),
                    align_center: true,
                    justify_center: true,
                    ..Style::default()
                },
                ..Attrs::default()
            },
            glyph,
        )
    };
    let mut input = InputHarness::new(tool(&ui, "first", "Undo · Ctrl+Z", true), &renderer);
    let pos = Point::new(6.0, 6.0);
    let cursor = mouse::Cursor::Available(pos);
    let start = Instant::now();
    let frame = |ms| {
        Event::Window(window::Event::RedrawRequested(
            start + Duration::from_millis(ms),
        ))
    };
    let name = |input: &mut InputHarness<'_>, id: &'static str, expected: &str| {
        let mut names = Names::default();
        input.operate(&mut names);
        assert_eq!(names.controls, [(widget::Id::new(id), expected.to_owned())]);
        assert!(names.painted.is_empty());
    };

    name(&mut input, "first", "Undo · Ctrl+Z");
    input.send(frame(0), cursor);
    input.replace(tool(&ui, "second", "Redo", true));
    input.send(frame(500), cursor);
    input.send(frame(1000), cursor);
    assert!(!input.has_overlay());
    input.replace(tool(&ui, "second", "Redo · Ctrl+Y", true));
    input.send(frame(1500), cursor);
    assert!(input.has_overlay());
    name(&mut input, "second", "Redo · Ctrl+Y");

    input.replace(tool(&ui, "third", "Apply and save", true));
    assert!(!input.has_overlay());
    input.send(frame(1510), cursor);
    input.send(frame(2509), cursor);
    assert!(!input.has_overlay());
    input.send(frame(2510), cursor);
    assert!(input.has_overlay());
    for show in [false, true] {
        ui.showtooltips = show;
        input.replace(tool(&ui, "third", "Apply and save", true));
        name(&mut input, "third", "Apply and save");
        assert!(!input.has_overlay());
        input.send(pointer_event(true, false, pos), cursor);
        assert_eq!(
            input.send(pointer_event(false, false, pos), cursor),
            vec![true]
        );
    }
    input.replace(tool(&ui, "third", "Apply and save", false));
    name(&mut input, "third", "Apply and save");
}

#[test]
fn full_cell_activation_and_keyboard_focus_survive_grid_reflow() {
    use super::{Attrs, Style, button, div, span};
    use crate::fluent_theme::Element;
    use crate::studio::{Tag, field::checkbox, flow::Item, style::Display};
    use iced::advanced::{Layout, Shell, layout, mouse, renderer::Headless, widget};
    use iced::{Event, Point, Size, keyboard};
    use iced::{Length, Rectangle};

    let renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
        Default::default(),
        Some("wgpu"),
    ))
    .expect("cell input requires the container renderer");
    let view = |enabled: bool| -> Element<'static, bool> {
        let action = Style {
            width: Length::Fill,
            height: Length::Shrink,
            min_height: 32.0,
            padding: [7.0, 8.0, 7.0, 8.0],
            ..Style::initial(Tag::Button, &Style::default(), true)
        };
        let caption = Style::initial(Tag::Text, &action, false);
        let content = "Select a model with a long display name that wraps";
        let label = span(
            Attrs {
                style: caption,
                ..Attrs::default()
            },
            content.into(),
        );
        let select = button(
            Attrs {
                id: Some("select".into()),
                press: Some(false),
                style: action,
                ..Attrs::default()
            },
            vec![Item::text(caption, content.into(), label)],
        );
        let toggle = Style {
            width: Length::Fill,
            padding: [5.0, 8.0, 5.0, 8.0],
            ..Style::initial(Tag::Checkbox, &Style::default(), true)
        };
        let labels = checkbox(
            Attrs {
                id: Some("labels".into()),
                disabled: !enabled,
                style: toggle,
                ..Attrs::default()
            },
            "Mask labels".into(),
            false,
            |checked| checked,
        );
        let gap = 6.0;
        div(
            Attrs {
                style: Style {
                    display: Display::Grid,
                    columns: 2,
                    breakpoint: 220.0 + gap,
                    gap,
                    ..Style::default()
                },
                ..Attrs::default()
            },
            vec![Item::new(action, select), Item::new(toggle, labels)],
        )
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

#[test]
fn a_single_child_obeys_alignment_and_scroll_padding() {
    use super::{Attrs, Style, div};
    use crate::studio::{flow::Item, style::Display};
    use crate::view::shared::transition::tests::renderer;
    use iced::advanced::{Layout, layout, widget};
    use iced::{Length, Rectangle, Size};

    #[derive(Default)]
    struct Inspect(Option<Rectangle>);
    impl widget::Operation for Inspect {
        fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
            visit(self);
        }
        fn container(&mut self, id: Option<&widget::Id>, bounds: Rectangle) {
            if id == Some(&widget::Id::from("child")) {
                self.0 = Some(bounds);
            }
        }
    }
    let renderer = renderer();
    let parent = Size::new(180.0, 80.0);
    let bounds = |style| {
        let child = iced::widget::container(iced::widget::space())
            .id("child")
            .width(40)
            .height(20);
        let mut view = div(
            Attrs::<()> {
                style,
                ..Default::default()
            },
            vec![Item::native(child.into())],
        );
        let mut tree = widget::Tree::new(&view);
        tree.diff(&mut view);
        let widget = view.as_widget_mut();
        let node = widget.layout(&mut tree, &renderer, &layout::Limits::new(parent, parent));
        let mut inspect = Inspect::default();
        widget.operate(&mut tree, Layout::new(&node), &renderer, &mut inspect);
        inspect.0.unwrap()
    };
    let mut style = Style {
        display: Display::Flex,
        width: Length::Fill,
        height: Length::Fill,
        align_center: true,
        justify_center: true,
        ..Style::default()
    };
    let centered = bounds(style);
    assert_eq!(centered.center(), Rectangle::with_size(parent).center());
    style.align_center = false;
    style.justify_center = false;
    style.overflow_y = taffy::Overflow::Scroll;
    let plain = bounds(style);
    style.padding = [3.0, 4.0, 5.0, 6.0];
    let inset = bounds(style);
    assert_eq!(
        inset.position(),
        plain.position() + iced::Vector::new(style.padding[3], style.padding[0])
    );
    assert_eq!(inset.size(), plain.size());
}

#[test]
fn headings_resolve_each_default_margin_against_the_final_font_size() {
    use super::{Attrs, Item, Style, span};
    use crate::studio::{Tag, flow::tests::layout};

    let heading = |style| {
        let caption = span(
            Attrs {
                style,
                ..Default::default()
            },
            "Title".into(),
        );
        Item::text(style, "Title".into(), caption)
    };
    let parent = Style {
        font_size: 20.,
        ..Style::default()
    };
    let h2 = Style::initial(Tag::H2, &parent, false);
    let h3 = Style::initial(Tag::H3, &parent, false);
    assert_eq!(h2.font_size, 30.);
    let mut small = Style {
        font_size: 21.,
        ..h2
    };
    small.margin[2] = 0.;
    let mut large = Style {
        font_size: 24.,
        ..h3
    };
    large.margin[0] = 0.;
    let reset = Style {
        margin: [0.; 4],
        ..h2
    };
    let node = layout(
        parent,
        [small, large, reset, h3, h2].map(heading).into(),
        256.,
    );
    let boxes = node.children();
    let mut y = 0.0;
    for (child, gap) in boxes.iter().zip([17.433334, 0., 24., 23.4, 24.9]) {
        let bounds = child.bounds();
        assert!((bounds.y - y - gap).abs() < 0.001);
        y = bounds.y + bounds.height;
    }
    assert!((node.size().height - y - 24.9).abs() < 0.001);
}

#[test]
fn rules_include_the_inset_and_share_only_automatic_side_margins() {
    use super::{Attrs, Item, Length, Style, hr};
    use crate::studio::{Tag, flow::tests::layout};
    use iced::Size;

    let parent = Style::default();
    let plain = Style::initial(Tag::Hr, &parent, false);
    let fixed = Style {
        width: Length::Fixed(48.),
        ..plain
    };
    let mut left = fixed;
    left.margin[3] = 0.;
    let mut right = fixed;
    right.margin[1] = 3.;
    let padded = Style {
        width: Length::Fixed(36.),
        padding: [2., 6., 2., 6.],
        ..plain
    };
    let border_box = Style {
        border_box: true,
        ..padded
    };
    let clamped = Style {
        max_width: 64.,
        ..plain
    };
    let studio = Style {
        width: Length::Fill,
        padding: [4., 0., 4., 0.],
        ..Style::initial(Tag::Hr, &parent, true)
    };
    let rule = |style| {
        Item::new(
            style,
            hr(Attrs {
                style,
                ..Default::default()
            }),
        )
    };
    let children = [
        plain, fixed, left, right, padded, border_box, clamped, studio,
    ]
    .map(rule);
    let node = layout(parent, children.into(), 256.);
    let boxes = node.children();
    assert_eq!(boxes[0].bounds().y, 8.);
    assert_eq!(boxes[1].bounds().y, 18.);
    for (child, (x, width, height)) in boxes.iter().zip([
        (0., 256., 2.),
        (103., 50., 2.),
        (0., 50., 2.),
        (203., 50., 2.),
        (103., 50., 6.),
        (110., 36., 6.),
        (95., 66., 2.),
        (0., 256., 9.),
    ]) {
        assert_eq!(child.bounds().x, x);
        assert_eq!(child.size(), Size::new(width, height));
    }
}

#[test]
fn inline_progress_uses_inherited_em_dimensions_insets_and_vertical_alignment() {
    use super::{Attrs, Item, Length, Style, progress};
    use crate::studio::{
        Tag,
        flow::tests::{layout, text},
    };
    use iced::Size;

    let bar = |style, id| {
        Item::new(
            style,
            progress(
                Attrs {
                    style,
                    id,
                    ..Default::default()
                },
                0.25,
            ),
        )
    };
    let parent = Style::default();
    let plain = Style::initial(Tag::Progress, &parent, false);
    for id in [None, Some("bar".into())] {
        let row = layout(
            parent,
            vec![text(parent, "A"), bar(plain, id), text(parent, "B")],
            256.,
        );
        let boxes = row.children();
        assert_eq!(row.size().height, 19.);
        assert_eq!(boxes[1].size(), Size::new(162., 18.));
        assert!((boxes[1].bounds().y - 0.2).abs() < 0.001);
        assert_eq!(boxes[2].bounds().x, boxes[0].size().width + 162.);
    }
    let large = Style {
        font_size: 20.,
        ..parent
    };
    let inherited = Style::initial(Tag::Progress, &large, false);
    let over = layout(large, vec![bar(inherited, None)], 76.);
    assert_eq!(over.children()[0].size(), Size::new(202., 22.));
    let fixed = Style {
        width: Length::Fixed(48.),
        height: Length::Fixed(19.),
        ..plain
    };
    let bounded = Style {
        width: Length::Shrink,
        height: Length::Shrink,
        max_width: 76.,
        min_height: 25.,
        ..plain
    };
    let row = layout(
        parent,
        vec![
            bar(fixed, None),
            bar(
                Style {
                    border_box: true,
                    ..fixed
                },
                Some("sized".into()),
            ),
            bar(bounded, None),
        ],
        256.,
    );
    let boxes = row.children();
    assert_eq!(boxes[0].size(), Size::new(50., 21.));
    assert_eq!(boxes[1].size(), Size::new(48., 19.));
    assert_eq!(boxes[2].size(), Size::new(78., 27.));
}

#[test]
fn clipped_children_only_accept_presses_on_exposed_axes() {
    use super::{Attrs, Style, button_child, div};
    use crate::studio::flow::Item;
    use crate::view::shared::transition::tests::{InputHarness, pointer_event, renderer};
    use iced::{Length, Point, advanced::mouse};
    use taffy::Overflow::{Clip, Hidden, Visible};
    let renderer = renderer();
    let item = Style {
        width: Length::Fixed(100.),
        height: Length::Fixed(100.),
        ..Style::default()
    };
    let box_style = Style {
        width: Length::Fixed(40.),
        height: Length::Fixed(40.),
        ..Style::default()
    };
    for (x, y, right, bottom) in [
        (Visible, Visible, true, true),
        (Clip, Clip, false, false),
        (Clip, Visible, false, true),
        (Visible, Clip, true, false),
        (Visible, Hidden, false, false),
    ] {
        let style = Style {
            overflow_x: x,
            overflow_y: y,
            ..box_style
        };
        let target = button_child(
            Attrs {
                style: item,
                press: Some(true),
                ..Default::default()
            },
            iced::widget::space().into(),
        );
        let panel = div(
            Attrs {
                style,
                ..Default::default()
            },
            vec![Item::new(item, target)],
        );
        let mut input = InputHarness::new(panel, &renderer);
        for touch in [false, true] {
            for (point, accepted) in [
                (Point::new(12., 12.), true),
                (Point::new(75., 12.), right),
                (Point::new(12., 75.), bottom),
            ] {
                let cursor = mouse::Cursor::Available(point);
                input.send(pointer_event(true, touch, point), cursor);
                let messages = input.send(pointer_event(false, touch, point), cursor);
                assert_eq!(
                    messages.len(),
                    usize::from(accepted),
                    "{x:?} {y:?} at {point:?}"
                );
            }
        }
    }
}

#[test]
fn inline_fill_respects_the_inner_box_and_falls_back_to_intrinsic_progress() {
    use super::{Attrs, Item, Length, Style, div, progress};
    use crate::studio::{Tag, flow::tests::layout};
    use iced::Size;

    let parent = Style {
        width: Length::Fixed(260.),
        height: Length::Fixed(60.),
        padding: [3.; 4],
        border_box: true,
        ..Style::default()
    };
    let full = Style {
        width: Length::Fill,
        height: Length::Fill,
        ..Style::initial(Tag::Progress, &parent, false)
    };
    let attrs = |style| Attrs {
        style,
        ..Default::default()
    };
    let measure = |parent, style| {
        let bar = Item::new(style, progress(attrs(style), 0.5));
        let frame = Item::new(parent, div(attrs(parent), vec![bar]));
        let node = layout(Style::default(), vec![frame], 300.);
        let content = &node.children()[0].children()[0];
        content.children()[0].size()
    };
    assert_eq!(measure(parent, full), Size::new(256., 56.));
    let border = Style {
        border_box: true,
        ..full
    };
    assert_eq!(measure(parent, border), Size::new(254., 54.));
    let larger = Style {
        min_width: 270.,
        min_height: 60.,
        ..full
    };
    assert_eq!(measure(parent, larger), Size::new(272., 62.));
    let auto = Style {
        height: Length::Fit,
        ..parent
    };
    let capped = Style {
        max_height: 44.,
        ..full
    };
    assert_eq!(measure(auto, capped), Size::new(256., 18.));
}
