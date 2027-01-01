//! Installed visual documents only arrange existing typed Iced children.
//! One immutable catalog is shared by all views. Selection belongs to the
//! current presentation thread, including independent native test runtimes.
mod apply;
mod retain;

use super::reader::{self, Caption, Kind, Node, exports::Application};
use super::{Attrs, Style, Tag, element, flow::Item, layout_data, preview};
use crate::fluent_theme::Element;
use iced::Color;
use std::cell::Cell;
use std::sync::OnceLock;

pub(super) use apply::{Pointer, apply, inherited};
pub(crate) use reader::exports::{ColorToken, Number};
/// One installed visual layout bound to the application's exported capabilities.
pub(crate) type Choice = reader::Choice<Application>;
/// Validated collection of available layouts and shared exported values.
pub(super) type Catalog = reader::Catalog<Application>;

/// Immutable default catalog initialized on first use.
static DEFAULTS: OnceLock<Catalog> = OnceLock::new();
thread_local! {
    //// Index of the current layout choice on this presentation thread.
    static ACTIVE: Cell<usize> = const { Cell::new(0) };
    //// Active appearance used by callbacks without direct access to an Iced theme.
    static DARK: Cell<bool> = const { Cell::new(true) };
}

/// Parse layout files and require their exports to match the compiled application capabilities.
fn read(files: &reader::Files<'_>) -> Result<Catalog, String> {
    let catalog = reader::parse(files, &layout_data::BINDINGS, Application::bind)?;
    if format!("{:?}", catalog.exports) != layout_data::EXPORTS {
        return Err("layout exports differ from installed capabilities".into());
    }
    Ok(catalog)
}

/// Report whether the built-in layout catalog has already been initialized.
pub(super) fn started() -> bool {
    DEFAULTS.get().is_some()
}

/// Changes are framed independently from ordinary text slots. The source
/// map borrows both the installed defaults and the launch packet. No paths
/// are opened here and no changes are visible before full validation.
pub(super) fn edited(mut input: &[u8]) -> Result<Catalog, String> {
    /// Consume a length-prefixed UTF-8 value or return none on malformed input.
    fn text<'a>(bytes: &mut &'a [u8]) -> Option<&'a str> {
        let len = u16::from_le_bytes(bytes.split_off(..2)?.try_into().ok()?);
        std::str::from_utf8(bytes.split_off(..len as usize)?).ok()
    }
    let mut files: reader::Files<'_> = layout_data::FILES.iter().copied().collect();
    let mut previous = "";
    /// Shared diagnostic for invalid runtime layout edits.
    const BAD: &str = "invalid layout update";
    if input.is_empty() {
        return Err(BAD.into());
    }
    while !input.is_empty() {
        let path = text(&mut input).ok_or(BAD)?;
        if path <= previous {
            return Err(BAD.into());
        }
        previous = path;
        let (op, rest) = input.split_first().ok_or(BAD)?;
        input = rest;
        let data = text(&mut input).ok_or(BAD)?;
        match op {
            0 if data.is_empty() && files.remove(path).is_some() => {}
            1 if files.get(path).copied() != Some(data) => {
                files.insert(path, data);
            }
            _ => return Err(BAD.into()),
        }
    }
    read(&files)
}

/// Borrow preview choices when installed or lazily parse and share the built-in catalog.
pub(crate) fn choices() -> &'static [Choice] {
    let catalog = preview::catalog().unwrap_or_else(|| {
        DEFAULTS.get_or_init(|| {
            read(&layout_data::FILES.iter().copied().collect())
                .expect("checked Studio layout source")
        })
    });
    &catalog.choices
}

/// Find the layout key, defaulting to the first choice on a miss.
fn index(key: &str) -> usize {
    choices()
        .iter()
        .position(|item| item.key == key)
        .unwrap_or_default()
}

/// Return the requested layout or the default choice.
pub(crate) fn resolve(key: &str) -> &'static Choice {
    &choices()[index(key)]
}
/// Select the matching layout on the current thread.
pub(crate) fn activate(key: &str) {
    ACTIVE.set(index(key));
}
/// Update both the thread's layout selection and dark-mode flag.
pub(crate) fn activate_appearance(key: &str, dark: bool) {
    activate(key);
    DARK.set(dark);
}
/// Retained GPU programs receive no Iced theme in their update callback.
pub(crate) fn active_color(key: ColorToken) -> Color {
    color(key, DARK.get())
}
/// Borrow the layout currently used to compose controls.
pub(crate) fn active() -> &'static Choice {
    &choices()[ACTIVE.get()]
}
/// Read a numeric token from the active layout's typed exports.
pub(crate) fn number(key: Number) -> f32 {
    active().values.number(key)
}
/// Convert an exported light or dark RGBA value to an Iced color.
pub(crate) fn color(key: ColorToken, dark: bool) -> Color {
    let [r, g, b, a] = active().values.color(key, dark);
    Color::from_rgba8(r, g, b, a as f32 / 255.)
}

/// Arrange existing typed children in the active region template and apply the outer frame.
pub(super) fn compose<'a, M: Clone + 'a>(
    attrs: Attrs<'a, M>,
    region: usize,
    children: Vec<Item<'a, M>>,
) -> Element<'a, M> {
    let root = &active().templates[region];
    let content = render(root, attrs.style, children);
    element::frame(attrs, content)
}

/// Build the checked root group and attach slot retention to the resulting view.
fn render<'a, M: Clone + 'a>(
    root: &'static Node,
    parent: Style,
    children: Vec<Item<'a, M>>,
) -> Element<'a, M> {
    let mut slots = retain::Slots::new(children);
    let style = apply::style(root, parent, Tag::Div);
    let Kind::Group(nodes) = &root.kind else {
        unreachable!("checked div root")
    };
    let children = nodes
        .iter()
        .map(|node| item(node, style, &mut slots))
        .collect();
    let view = element::div(
        Attrs {
            style,
            ..Default::default()
        },
        children,
    );
    slots.finish(root, view)
}

/// Project one layout node into a styled child or consume its existing named slot.
fn item<'a, M: Clone + 'a>(
    node: &'static Node,
    parent: Style,
    slots: &mut retain::Slots<'a, M>,
) -> Item<'a, M> {
    let tag = match &node.kind {
        Kind::Slot(index) => return slots.take(*index),
        Kind::Group(_) => Tag::Div,
        Kind::Image(_) => Tag::Img,
        Kind::Text(kind, _) => match kind {
            Caption::H2 => Tag::H2,
            Caption::H3 => Tag::H3,
            Caption::Span => Tag::Span,
            Caption::Text => Tag::Text,
        },
    };
    let style = apply::style(node, parent, tag);
    let attrs = Attrs {
        style,
        ..Default::default()
    };
    let child = match &node.kind {
        Kind::Group(nodes) => {
            let children = nodes.iter().map(|n| item(n, style, slots)).collect();
            Item::new(style, element::div(attrs, children))
        }
        Kind::Image(index) => Item::new(style, element::img(attrs, layout_data::IMAGES[*index])),
        Kind::Text(_, text) => Item::text(
            style,
            text.as_str().into(),
            element::span(attrs, text.as_str().into()),
        ),
        Kind::Slot(_) => unreachable!(),
    };
    if node.space {
        child.preceded_by_space()
    } else {
        child
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::gui_inspector::Snapshot;
    use crate::test_support::widgets::{InputHarness, renderer};
    use iced::advanced::widget::{Id, Operation, operation};
    use iced::{Fill, Size};

    type Sample = (f32, [[u8; 4]; 2]);
    fn sample() -> &'static [reader::Choice<Sample>] {
        static SAMPLE: OnceLock<reader::Catalog<Sample>> = OnceLock::new();
        &SAMPLE.get_or_init(||{
            let bindings=reader::Bindings{
                regions:&[("pair",&["first","second"])],
                targets:&[],assets:&[],
            };
            let files=reader::Files::from([
                (reader::INDEX,r#"<layout key="side" label="Side" templates="side.studio.html" styles="base.scss"/>
                <layout key="over" label="Over" templates="over.studio.html" styles="base.scss over.scss"/>"#),
                ("layouts/side.studio.html",r#"<template name="pair"><div class="row"><slot name="first"/><slot name="second"/></div></template>"#),
                ("layouts/over.studio.html",r#"<template name="pair"><div class="column"><h3>Actions</h3><div class="inset"><slot name="second"/></div><slot name="first"/></div></template>"#),
                ("layouts/base.scss",r#"$gap:4px; @export $gap;
                @theme light { $paper:#abcdef; } @theme dark { $paper:#123456; }
                @export $paper;
                .row { display:grid; grid-template-columns:1fr 1fr; gap:$gap; }
                .column { display:flex; flex-direction:column; }
                .inset { padding:2px; background:$paper; }"#),
                ("layouts/over.scss",r#"$gap:8px; @theme dark { $paper:#335577; }"#),
            ]);
            reader::parse(&files,&bindings,|at,tokens| Ok((
                tokens.number(at,"gap",reader::Unit::Pixels)?,tokens.color(at,"paper")?
            ))).unwrap()
        }).choices
    }

    fn view(choice: &'static reader::Choice<Sample>) -> Element<'static, bool> {
        let controls = ["first", "second"].map(|name| {
            let style = Style {
                width: Fill,
                min_width: 0.,
                ..Default::default()
            };
            let button = iced::widget::button(name)
                .id(name)
                .focusable()
                .on_press(name == "first");
            Item::new(
                style,
                iced::widget::container(button)
                    .id(format!("box-{name}"))
                    .width(Fill)
                    .into(),
            )
        });
        render(&choice.templates[0], Style::default(), controls.into())
    }

    #[test]
    fn required_exports_are_checked_before_the_installed_catalog_is_published() {
        let files: reader::Files<'_> = layout_data::FILES.iter().copied().collect();
        let catalog = read(&files).unwrap();
        assert_eq!(catalog.choices.len(), choices().len());
        for choice in &catalog.choices {
            assert!(choice.values.number(Number::RailWidth).is_finite());
            assert_eq!(choice.values.number(Number::PlotMinHeight), 180.);
            assert_eq!(choice.values.number(Number::PlotGap), 1.);
            for dark in [true, false] {
                assert_eq!(
                    choice.values.color(ColorToken::Ink, dark),
                    resolve(&choice.key).values.color(ColorToken::Ink, dark)
                );
                let surface = if choice.key == "stage" {
                    ColorToken::Ground
                } else {
                    ColorToken::Panel
                };
                assert_eq!(
                    choice.values.color(ColorToken::PlotSurface, dark),
                    choice.values.color(surface, dark)
                );
                activate_appearance(&choice.key, dark);
                for token in [
                    ColorToken::PlotLoss,
                    ColorToken::PlotAp,
                    ColorToken::PlotRecall,
                    ColorToken::PlotRate,
                ] {
                    assert_eq!(active_color(token), color(token, dark));
                    assert_ne!(active_color(token), color(token, !dark));
                }
            }
        }
        activate_appearance("", true);
        let path = "layouts/stage.scss";
        let local = format!(
            "{}\n$plot-gap: 4px;",
            files[path].replace("#8bbefa", "#012345")
        );
        let mut packet = Vec::new();
        for value in [path, &local] {
            packet.extend((value.len() as u16).to_le_bytes());
            packet.extend(value.as_bytes());
            if value == path {
                packet.push(1);
            }
        }
        let modified = edited(&packet).unwrap();
        let stage = &modified
            .choices
            .iter()
            .find(|c| c.key == "stage")
            .unwrap()
            .values;
        assert_eq!(stage.color(ColorToken::PlotRate, true), [1, 35, 69, 255]);
        assert_eq!(stage.color(ColorToken::PlotRate, false), [31, 91, 164, 255]);
        assert_eq!(stage.number(Number::PlotGap), 4.);
        for (original, replacement, expected) in [
            (
                "@export $rail-width;",
                "",
                "missing required layout export '$rail-width'",
            ),
            ("@export $ink;", "", "missing required layout export '$ink'"),
            (
                "@export $plot-rate;",
                "",
                "missing required layout export '$plot-rate'",
            ),
            (
                "$plot-gap: 1px;",
                "$plot-gap: 1%;",
                "'$plot-gap' must use Pixels",
            ),
            (
                "$rail-width: 0px;",
                "$rail-width: 0%;",
                "'$rail-width' must use Pixels",
            ),
        ] {
            let (path, source) = layout_data::FILES
                .iter()
                .copied()
                .find(|(_, text)| text.contains(original))
                .unwrap();
            let changed = source.replace(original, replacement);
            let mut proposed = files.clone();
            proposed.insert(path, &changed);
            let message = read(&proposed)
                .err()
                .expect("invalid export should reject the whole package");
            assert!(message.contains(expected), "{message}");
        }
    }

    #[test]
    fn keyed_controls_survive_nested_moves_and_remeasure_with_the_new_template() {
        let [side, over] = sample() else {
            unreachable!()
        };
        assert_eq!(side.values.0, 4.);
        assert_eq!(over.values.0, 8.);
        assert_eq!(
            over.values.1,
            [[0xab, 0xcd, 0xef, 0xff], [0x33, 0x55, 0x77, 0xff]]
        );
        let renderer = renderer();
        let inspect = |choice| Snapshot::inspect(view(choice), &renderer, Size::new(244., 320.));
        let row = inspect(side);
        assert_eq!(row.region_width("box-first"), Some(120.));
        assert_eq!(row.focusable_ids(), ["first", "second"]);
        let column = inspect(over);
        assert_eq!(column.first_text(), Some("Actions"));
        assert_eq!(column.focusable_ids(), ["second", "first"]);
        let mut harness = InputHarness::new(view(side), &renderer);
        let first = Id::new("first");
        harness.operate(&mut operation::focusable::focus(first.clone()));
        for choice in [side, over, side] {
            harness.replace(view(choice));
            let mut focus = operation::focusable::find_focused();
            harness.operate(&mut operation::black_box(&mut focus));
            assert!(matches!(focus.finish(),operation::Outcome::Some(id) if id==first));
        }
    }
}
