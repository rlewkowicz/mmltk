//! Read the final styles returned to Iced during an integration draw. The
//! control identities label the existing audit records, never a color lookup.
use super::{
    BENCHMARK_OVERRIDE, COMPILE_DATASET, DATASET_BROWSE, EXPLORE_OPEN, Owner, TRAIN_MODEL_CARD,
    record, report_rendered_control_style,
};
use crate::fluent_theme::Theme;
use crate::integration_control::reporting_enabled;
use crate::view::workflow::model_card;
use iced::advanced::widget::{self, Id, Operation, operation::Outcome};
use iced::widget::{Button, Checkbox, Container, button, checkbox, container};
use iced::{Background, Color, Rectangle};
use std::cell::RefCell;

/// Map observed control identities to audit labels independently of their rendered colors.
const CONTROLS: [(&str, &str); 6] = [
    (DATASET_BROWSE, "shared-primary"),
    (COMPILE_DATASET, "shared-secondary"),
    (model_card::TRAIN_CUSTOM_ID, "shared-secondary"),
    (model_card::TRAIN_ACTION_ID, "shared-secondary"),
    (EXPLORE_OPEN, "shared-primary"),
    (BENCHMARK_OVERRIDE, "benchmark-accent"),
];

/// Find a monitored widget's sample slot by stable identifier.
fn index(control: &str) -> Option<usize> {
    CONTROLS.iter().position(|&(id, _)| id == control)
}

/// Final color evidence from an enabled, unhovered control.
#[derive(Clone, Copy)]
struct Ink {
    /// Resolved button background or checkbox text color.
    color: Color,
    /// Store the declared accent, neutral foreground, drawn outline and neutral surface in order.
    checkbox: Option<[Color; 4]>,
}

/// Collect actual style resolutions during one Iced draw.
#[derive(Default)]
struct Paint {
    /// Latest ordinary color for each monitored control drawn in this pass.
    colors: [Option<Ink>; CONTROLS.len()],
    /// Selected tab border width and background presence.
    navigation: Option<(f32, bool)>,
    /// First card border width and whether both background and text resolved.
    card: Option<(f32, bool)>,
    /// Primary button border width and background presence.
    primary: Option<(f32, bool)>,
}

thread_local! {
    //// Scope paint capture to the active draw on this thread.
    static PAINT: RefCell<Option<Paint>> = const { RefCell::new(None) };
}

/// Accumulate a style observation only while a draw is being sampled.
fn observe(record: impl FnOnce(&mut Paint)) {
    PAINT.with_borrow_mut(|active| {
        if let Some(paint) = active {
            record(paint);
        }
    });
}

/// Identify a button whose resolved paint contributes to integration evidence.
#[derive(Clone, Copy)]
pub(crate) struct ButtonSample(
    /// Index into the shared control observation slots.
    usize,
);

impl ButtonSample {
    /// Return a sample only for an identified, monitored button while reporting.
    pub(crate) fn for_id(id: Option<&str>) -> Option<Self> {
        let id = id?;
        if !reporting_enabled() {
            return None;
        }
        index(id).map(Self)
    }

    /// Wrap the resolver to capture active solid backgrounds while preserving its returned style.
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

/// Capture active checkbox text and reference colors while applying the original resolved style.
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

/// Observe the selected tab's resolved border and fill during rendering.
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

/// Sample the first card's resolved border, fill and text availability per draw.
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

/// Save the primary action's actual border and fill state in this draw.
pub(super) fn primary(style: button::Style) {
    observe(|paint| paint.primary = Some((style.border.width, style.background.is_some())));
}

/// Join measurements and paint that may arrive in either order during scrolling.
#[derive(Default)]
struct Sample {
    /// Retain the last active color until location evidence is available.
    color: Option<Ink>,
    /// Most recent measured rectangle for this widget.
    bounds: Option<Rectangle>,
    /// Scaled marker and label rectangles for a checkbox input.
    indicator: Option<[[f64; 4]; 2]>,
    /// Suppress further style reports after the first complete observation.
    reported: bool,
}

/// Track control evidence across draws within a reporting session.
#[derive(Default)]
pub(super) struct Observations {
    /// Accumulate paint and layout independently for each monitored widget.
    samples: [Sample; CONTROLS.len()],
    /// Emit shell evidence only once after all three components appear together.
    shell_reported: bool,
}

impl Observations {
    /// Publish a widget's resolved paint and geometry once both have arrived.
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

    /// Merge ordinary control colors and report shell widths and resolution flags from one complete
    /// draw.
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
            record!(
                "integration.fluent_shell",
                "navigation",
                if theme.is_dark() { "dark" } else { "light" },
                [
                    nav.0.into(),
                    card.0.into(),
                    primary.0.into(),
                    f64::from(u8::from(nav.1 && card.1 && primary.1)),
                ],
            );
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

    /// Save located bounds and scaled indicator geometry, then attempt to publish the paired
    /// observation.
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
    /// Capture styles while rendering and restore any enclosing draw before merging the results.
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

/// Inspect the training model card's title and actual status value separately from the caption.
#[derive(Default)]
struct ModelCopy {
    /// Text observed outside the status subtree for the card title.
    title: Option<String>,
    /// Distinguish status text from the model title while descending.
    status: bool,
    /// Mark the next traversal as entering the identified training status container.
    entering_status: bool,
    /// Reserve the first status fragment for the caption.
    caption: bool,
    /// Record whether the first value fragment has positive bounds and nonblank content.
    value: Option<bool>,
}

impl Operation for ModelCopy {
    /// Recognize the status container before descending into its children.
    fn container(&mut self, id: Option<&Id>, _: Rectangle) {
        self.entering_status = id == Some(&Id::from(model_card::TRAIN_STATUS_ID));
    }

    /// Restore the enclosing status context after visiting descendants.
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn Operation)) {
        let previous = self.status;
        self.status |= std::mem::take(&mut self.entering_status);
        visit(self);
        self.status = previous;
    }

    /// Collect title text or measure the first status fragment following the caption.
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

    /// Report title and visible status presence without counting the caption as a value.
    fn finish(&self) -> Outcome<()> {
        if let Some(title) = &self.title {
            // The first status fragment is its caption. An empty value must
            // not count as an observed status just because the caption exists.
            record!(
                "integration.model_copy",
                TRAIN_MODEL_CARD,
                title,
                [f64::from(u8::from(self.value == Some(true))), 0.0, 0.0, 0.0],
            );
        }
        Outcome::None
    }
}

/// Restrict title and status inspection to the training model card.
pub(in crate::integration_control) fn model_copy() -> impl Operation {
    widget::operation::scope(TRAIN_MODEL_CARD.into(), ModelCopy::default())
}
