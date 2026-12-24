//! A paint-only decoration for arbitrary site elements. The child's existing
//! layout node, hit area, state, operation tree and overlays stay intact.
mod border;

use crate::decoration::{Decoration, Frame};
use crate::fluent_theme::{Element, Theme};
use crate::studio::motion::{self, Animation, Clock};
use iced::advanced::{Renderer as _, Shell, Widget, widget};
use iced::widget::button;
use iced::{Color, Rectangle};
use std::cell::{Cell, OnceCell};

pub(crate) struct Effect {
    pub(crate) continuous: bool,
    pub(crate) progress_border: bool,
    pub(crate) width: f32,
    pub(crate) radius: f32,
    pub(crate) animation: Option<Animation>,
}

impl Effect {
    pub(crate) fn wrap<'a, M: 'a>(self, child: Element<'a, M>) -> Element<'a, M> {
        Decorated {
            effect: self,
            inspection: INSPECT.get().map(|report| {
                Box::new(Inspection {
                    report,
                    id: String::new(),
                    label: String::new(),
                })
            }),
        }
        .wrap(child)
    }
}

#[derive(Default)]
pub(super) struct State {
    clock: Clock,
    resources: OnceCell<super::quad::Resources<3>>,
}

struct Decorated {
    effect: Effect,
    inspection: Option<Box<Inspection>>,
}

impl Decoration for Decorated {
    type State = State;

    fn reconcile(&self, state: &mut State) {
        state.clock.reconcile(self.effect.animation);
    }

    fn inspection(&mut self) -> Option<&mut dyn widget::Operation> {
        let inspection = self.inspection.as_deref_mut()?;
        inspection.id.clear();
        inspection.label.clear();
        Some(inspection)
    }

    fn redraw<M>(
        &self,
        tree: &mut widget::Tree,
        now: iced::time::Instant,
        visible: Option<Rectangle>,
        shell: &mut Shell<'_, M>,
    ) {
        // Update every animation clock. Only a visible time-driven loop
        // requests a new draw independently of the presentation surface.
        if self.effect.animation.is_some()
            && tree
                .state
                .downcast_mut::<State>()
                .clock
                .redraw(visible.is_some(), now)
            && self.effect.continuous
        {
            shell.request_redraw();
        }
    }

    fn draw<M>(&self, frame: Frame<'_, M>, renderer: &mut iced::Renderer) {
        let Frame {
            tree,
            theme,
            style,
            layout,
            cursor,
            viewport,
            ..
        } = frame;
        let state = tree.state.downcast_ref::<State>();
        let mut draw = || state.clock.paint(theme, || frame.draw(renderer));
        let (phase, button) = if self.inspection.is_some() {
            motion::scoped(&BUTTON, Some(None), || (draw(), BUTTON.get().flatten()))
        } else {
            (draw(), None)
        };
        if !self.effect.progress_border && button.is_none() {
            return;
        }
        let bounds = layout.bounds();
        let Some(clip) = bounds.intersection(viewport) else {
            return;
        };
        let blue = theme.tokens().brand_foreground1.mix(Color::WHITE, 0.6);
        let (radius, width) = border::dimensions(bounds, self.effect.radius, self.effect.width);
        if let (Some(inspection), Some(style)) = (&self.inspection, button) {
            (inspection.report)(ButtonDraw {
                id: &inspection.id,
                label: &inspection.label,
                active: self.effect.progress_border,
                dark: theme.is_dark(),
                phase,
                bounds,
                viewport: *viewport,
                scale: renderer.scale_factor().unwrap_or(1.0),
                radius,
                width,
                blue,
                style,
            });
        }
        if !self.effect.progress_border || width <= 0.0 {
            return;
        }
        let shader = iced::widget::shader(border::Border {
            phase,
            blue,
            radius,
            width,
        });
        let paint = |renderer: &mut iced::Renderer| {
            <_ as Widget<M, Theme, iced::Renderer>>::draw(
                &shader, tree, renderer, theme, style, layout, cursor, viewport,
            );
        };
        if bounds.is_within(viewport) {
            paint(renderer);
        } else {
            renderer.with_layer(clip, paint);
        }
    }
}

// Only opt-in integration observers collect identifiers or text. Pair the
// actual resolved button appearance with the sample used for this same draw.
pub(crate) struct ButtonDraw<'a> {
    pub(crate) id: &'a str,
    pub(crate) label: &'a str,
    pub(crate) active: bool,
    pub(crate) dark: bool,
    pub(crate) phase: f32,
    pub(crate) bounds: Rectangle,
    pub(crate) viewport: Rectangle,
    pub(crate) scale: f32,
    pub(crate) radius: f32,
    pub(crate) width: f32,
    pub(crate) blue: Color,
    pub(crate) style: button::Style,
}

type Report = fn(ButtonDraw<'_>);

thread_local! {
    static INSPECT: Cell<Option<Report>> = const { Cell::new(None) };
    static BUTTON: Cell<Option<Option<button::Style>>> = const { Cell::new(None) };
}

pub(crate) fn inspect<T>(report: Report, build: impl FnOnce() -> T) -> T {
    motion::scoped(&INSPECT, Some(report), build)
}

pub(crate) fn observe_button(style: button::Style) {
    if BUTTON.get().is_some() {
        BUTTON.set(Some(Some(style)));
    }
}

struct Inspection {
    report: Report,
    id: String,
    label: String,
}

impl widget::Operation for Inspection {
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
        visit(self);
    }

    fn container(&mut self, id: Option<&widget::Id>, _: Rectangle) {
        if self.id.is_empty()
            && let Some(id) = id
        {
            self.id = id.to_string();
        }
    }

    fn text(&mut self, _: Option<&widget::Id>, _: Rectangle, text: &str) {
        self.label.push_str(text);
    }
}

#[cfg(test)]
mod tests;
