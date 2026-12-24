//! Read the final styles returned to Iced during an integration draw. The
//! control identities label the existing audit records, never a color lookup.
use super::{
    BENCHMARK_OVERRIDE, COMPILE_DATASET, DATASET_BROWSE, EXPLORE_OPEN, Owner, TRAIN_MODEL_CARD,
    emit, report_rendered_control_style,
};
use crate::fluent_theme::Theme;
use crate::integration_control::reporting_enabled;
use crate::view::workflow::model_card;
use iced::advanced::widget::{self, Id, Operation, operation::Outcome};
use iced::widget::{Button, Checkbox, Container, button, checkbox, container};
use iced::{Background, Color, Rectangle};
use std::cell::RefCell;

const CONTROLS: [(&str, &str); 6] = [
    (DATASET_BROWSE, "shared-primary"),
    (COMPILE_DATASET, "shared-secondary"),
    (model_card::TRAIN_CUSTOM_ID, "shared-secondary"),
    (model_card::TRAIN_ACTION_ID, "shared-secondary"),
    (EXPLORE_OPEN, "shared-primary"),
    (BENCHMARK_OVERRIDE, "benchmark-accent"),
];

fn index(control: &str) -> Option<usize> {
    CONTROLS.iter().position(|&(id, _)| id == control)
}

#[derive(Clone, Copy)]
struct Ink {
    color: Color,
    // Resolved site declaration, unaccented text, actual outline and surface.
    checkbox: Option<[Color; 4]>,
}

#[derive(Default)]
struct Paint {
    colors: [Option<Ink>; CONTROLS.len()],
    navigation: Option<(f32, bool)>,
    card: Option<(f32, bool)>,
    primary: Option<(f32, bool)>,
}

thread_local! {
    static PAINT: RefCell<Option<Paint>> = const { RefCell::new(None) };
}

fn observe(record: impl FnOnce(&mut Paint)) {
    PAINT.with_borrow_mut(|active| {
        if let Some(paint) = active {
            record(paint);
        }
    });
}

#[derive(Clone, Copy)]
pub(crate) struct ButtonSample(usize);

impl ButtonSample {
    pub(crate) fn for_id(id: Option<&str>) -> Option<Self> {
        let id = id?;
        if !reporting_enabled() {
            return None;
        }
        index(id).map(Self)
    }

    pub(crate) fn observe<'a>(
        self,
        resolve: impl Fn(&Theme, button::Status) -> button::Style + 'a,
    ) -> impl Fn(&Theme, button::Status) -> button::Style + 'a {
        move |theme, status| {
            let style = resolve(theme, status);
            if status == button::Status::Active
                && let Some(Background::Color(color)) = style.background
            {
                observe(|paint| {
                    paint.colors[self.0] = Some(Ink {
                        color,
                        checkbox: None,
                    })
                });
            }
            style
        }
    }
}

#[cfg(test)]
pub(crate) fn observe_button<'a, M>(
    control: Button<'a, M, Theme>,
    id: &'static str,
    resolve: impl Fn(&Theme, button::Status) -> button::Style + 'a,
) -> Button<'a, M, Theme> {
    if let Some(sample) = ButtonSample::for_id(Some(id)) {
        control.style(sample.observe(resolve))
    } else {
        control.style(resolve)
    }
}

pub(crate) fn observe_checkbox<'a, M>(
    control: Checkbox<'a, M, Theme>,
    id: Option<&str>,
    resolve: impl Fn(&Theme, checkbox::Status) -> (Color, checkbox::Style) + 'a,
) -> Checkbox<'a, M, Theme> {
    if reporting_enabled()
        && let Some(slot) = id.and_then(index)
    {
        control.style(move |theme, status| {
            let (declared, style) = resolve(theme, status);
            if matches!(status, checkbox::Status::Active { .. }) {
                observe(|paint| {
                    paint.colors[slot] = style.text_color.map(|color| Ink {
                        color,
                        checkbox: Some([
                            declared,
                            theme.tokens().neutral_foreground1,
                            style.border.color,
                            theme.tokens().neutral_background1,
                        ]),
                    });
                });
            }
            style
        })
    } else {
        control.style(move |theme, status| resolve(theme, status).1)
    }
}

pub(crate) fn observe_navigation<'a, M>(
    tab: Button<'a, M, Theme>,
    selected: bool,
    resolve: impl Fn(&Theme, button::Status) -> button::Style + 'a,
) -> Button<'a, M, Theme> {
    if selected && reporting_enabled() {
        tab.style(move |theme, status| {
            let style = resolve(theme, status);
            observe(|paint| {
                paint.navigation = Some((style.border.width, style.background.is_some()))
            });
            style
        })
    } else {
        tab.style(resolve)
    }
}

pub(crate) fn observe_card<'a, M>(
    panel: Container<'a, M, Theme>,
    resolve: impl Fn(&Theme) -> container::Style + 'a,
) -> Container<'a, M, Theme> {
    if reporting_enabled() {
        panel.style(move |theme| {
            let style = resolve(theme);
            observe(|paint| {
                paint.card.get_or_insert((
                    style.border.width,
                    style.background.is_some() && style.text_color.is_some(),
                ));
            });
            style
        })
    } else {
        panel.style(resolve)
    }
}

pub(super) fn primary(style: button::Style) {
    observe(|paint| paint.primary = Some((style.border.width, style.background.is_some())));
}

#[derive(Default)]
struct Sample {
    color: Option<Ink>,
    bounds: Option<Rectangle>,
    indicator: Option<[[f64; 4]; 2]>,
    reported: bool,
}

#[derive(Default)]
pub(super) struct Observations {
    samples: [Sample; CONTROLS.len()],
    shell_reported: bool,
}

impl Observations {
    fn report(&mut self, index: usize) {
        let sample = &mut self.samples[index];
        if !sample.reported
            && let (Some(color), Some(bounds)) = (sample.color, sample.bounds)
        {
            let (id, semantic) = CONTROLS[index];
            sample.reported = true;
            let channels = |c: Color| [c.r, c.g, c.b, c.a].map(f64::from);
            let checkbox = color.checkbox.map(|references| references.map(channels));
            report_rendered_control_style(
                id,
                semantic,
                channels(color.color),
                bounds,
                checkbox.as_ref().map_or(&[], |refs| refs.as_slice()),
                sample
                    .indicator
                    .as_ref()
                    .map_or(&[], |areas| areas.as_flattened()),
            );
        }
    }

    fn painted(&mut self, theme: &Theme, frame: Paint) {
        // Location and drawing can arrive in either order on a scroll. Keep
        // the latest ordinary (enabled, unhovered) paint of each target.
        for (slot, color) in frame.colors.into_iter().enumerate() {
            if let Some(color) = color {
                self.samples[slot].color = Some(color);
                self.report(slot);
            }
        }
        if !self.shell_reported
            && let (Some(nav), Some(card), Some(primary)) =
                (frame.navigation, frame.card, frame.primary)
        {
            self.shell_reported = true;
            emit(|sink| {
                sink.record(
                    "integration.fluent_shell",
                    "navigation",
                    if theme.is_dark() { "dark" } else { "light" },
                    [
                        nav.0.into(),
                        card.0.into(),
                        primary.0.into(),
                        f64::from(u8::from(nav.1 && card.1 && primary.1)),
                    ],
                )
            });
        }
    }

    #[cfg(test)]
    pub(super) fn empty(&self) -> bool {
        !self.shell_reported
            && self
                .samples
                .iter()
                .all(|sample| !sample.reported && sample.color.is_none() && sample.bounds.is_none())
    }
}

#[test]
fn shell_reports_each_drawn_border_in_order_and_all_resolution_flags() {
    let capture = super::Capture::new(true);
    let theme = crate::fluent_theme::app_theme(true);
    for missing in [None, Some(0), Some(1), Some(2)] {
        let mut observed = Observations::default();
        observed.painted(
            &theme,
            Paint {
                navigation: Some((0.5, missing != Some(0))),
                card: Some((1.75, missing != Some(1))),
                primary: Some((0.0, missing != Some(2))),
                ..Paint::default()
            },
        );
        assert_eq!(
            capture.records(),
            [(
                "integration.fluent_shell".into(),
                "navigation".into(),
                "dark".into(),
                [0.5, 1.75, 0.0, if missing.is_none() { 1.0 } else { 0.0 }],
            )]
        );
    }
}

impl super::State {
    #[cfg(test)]
    pub(in crate::integration_control) fn has_style_observations(&self) -> bool {
        !self.rendered.empty()
    }

    pub(in crate::integration_control) fn style(
        &mut self,
        id: &str,
        bounds: Rectangle,
        area: Option<widget::operation::InputArea>,
        scale: f32,
    ) {
        if let Some(slot) = index(id) {
            let sample = &mut self.rendered.samples[slot];
            sample.bounds = Some(bounds);
            if let Some(widget::operation::InputArea::Indicator { marker, label }) = area {
                sample.indicator = Some([marker, label].map(|rect| {
                    [rect.x, rect.y, rect.width, rect.height].map(|value| f64::from(value * scale))
                }));
            }
            self.rendered.report(slot);
        }
    }
}

impl Owner {
    pub(in crate::integration_control) fn draw(&self, theme: &Theme, render: impl FnOnce()) {
        if !reporting_enabled() {
            return render();
        }
        let parent = PAINT.replace(Some(Paint::default()));
        render();
        let frame = PAINT.replace(parent).expect("scoped integration draw");
        self.observe(|state| state.rendered.painted(theme, frame));
    }
}

#[derive(Default)]
struct ModelCopy {
    title: Option<String>,
    status: bool,
    entering_status: bool,
    caption: bool,
    value: Option<bool>,
}

impl Operation for ModelCopy {
    fn container(&mut self, id: Option<&Id>, _: Rectangle) {
        self.entering_status = id == Some(&Id::from(model_card::TRAIN_STATUS_ID));
    }

    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn Operation)) {
        let previous = self.status;
        self.status |= std::mem::take(&mut self.entering_status);
        visit(self);
        self.status = previous;
    }

    fn text(&mut self, _: Option<&Id>, bounds: Rectangle, text: &str) {
        let visible = bounds.width > 0.0 && bounds.height > 0.0;
        if self.status {
            if self.caption {
                self.value.get_or_insert(visible && !text.trim().is_empty());
            } else {
                self.caption = true;
            }
        } else if visible && self.title.is_none() {
            self.title = Some(text.to_owned());
        }
    }

    fn finish(&self) -> Outcome<()> {
        if let Some(title) = &self.title {
            // The first status fragment is its caption. An empty value must
            // not count as an observed status just because the caption exists.
            emit(|sink| {
                sink.record(
                    "integration.model_copy",
                    TRAIN_MODEL_CARD,
                    title,
                    [f64::from(u8::from(self.value == Some(true))), 0.0, 0.0, 0.0],
                )
            });
        }
        Outcome::None
    }
}

pub(in crate::integration_control) fn model_copy() -> impl Operation {
    widget::operation::scope(TRAIN_MODEL_CARD.into(), ModelCopy::default())
}
