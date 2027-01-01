//! A paint-only decoration for arbitrary site elements. The child's existing
//! layout node, hit area, state, operation tree and overlays stay intact.
mod border;

use crate::decoration::{Decoration, Frame};
use crate::fluent_theme::{Element, Theme};
use crate::studio::local;
use crate::studio::motion::{Animation, Clock};
use iced::advanced::{Renderer as _, Shell, Widget, widget};
use iced::widget::button;
use iced::{Color, Rectangle};
use std::cell::{Cell, OnceCell};

/// Describes paint-only animation around an existing widget.
pub(crate) struct Effect {
    /// Whether a visible running animation should schedule its own redraws.
    pub(crate) continuous: bool,
    /// Whether to draw the animated perimeter over the child.
    pub(crate) progress_border: bool,
    /// Requested border thickness in logical pixels.
    pub(crate) width: f32,
    /// Requested outer corner radius in logical pixels.
    pub(crate) radius: f32,
    /// Optional motion specification driving themed paint.
    pub(crate) animation: Option<Animation>,
}

impl Effect {
    /// Decorate a child while preserving layout, hit area, operations and overlays.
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

/// Retains animation progress and shader bindings for a decorated widget.
#[derive(Default)]
pub(super) struct State {
    /// Animation clock shared by child paint and border phase.
    clock: Clock,
    /// Per-widget GPU resources created on the first border draw.
    resources: OnceCell<super::quad::Resources<3>>,
}

/// Combines paint policy with an optional draw observer.
struct Decorated {
    /// Border and animation configuration resolved for the child.
    effect: Effect,
    /// Optional operation for collecting button identity during integration inspection.
    inspection: Option<Box<Inspection>>,
}

impl Decoration for Decorated {
    /// Use the decoration's retained clock and GPU resources between frames.
    type State = State;

    /// Synchronize the retained clock with the current animation specification.
    fn reconcile(&self, state: &mut State) {
        state.clock.reconcile(self.effect.animation);
    }

    /// Clear captured identity and text before returning an enabled inspection operation.
    fn inspection(&mut self) -> Option<&mut dyn widget::Operation> {
        let inspection = self.inspection.as_deref_mut()?;
        inspection.id.clear();
        inspection.label.clear();
        Some(inspection)
    }

    /// Advance animation time and request independent redraws only for visible continuous motion.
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

    /// Paint the child, report its resolved appearance when observed and clip the optional border
    /// to the viewport.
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
            local::scoped(&BUTTON, Some(None), || (draw(), BUTTON.get().flatten()))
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

/// Reports button identity and effective styling from the same draw sample to an opt-in observer.
pub(crate) struct ButtonDraw<'a> {
    /// First container identifier borrowed for this observation.
    pub(crate) id: &'a str,
    /// Combined child text borrowed for the callback.
    pub(crate) label: &'a str,
    /// Whether the progress border was requested for this draw.
    pub(crate) active: bool,
    /// Whether the current theme uses dark appearance.
    pub(crate) dark: bool,
    /// Animation phase sampled while painting the child.
    pub(crate) phase: f32,
    /// Button rectangle in logical coordinates.
    pub(crate) bounds: Rectangle,
    /// Visible clipping rectangle in the same coordinate space.
    pub(crate) viewport: Rectangle,
    /// Renderer scale factor, defaulting to one when unavailable.
    pub(crate) scale: f32,
    /// Clamped corner radius in logical pixels for this draw.
    pub(crate) radius: f32,
    /// Clamped band thickness in logical pixels for this draw.
    pub(crate) width: f32,
    /// Lightened brand color supplied to the perimeter shader.
    pub(crate) blue: Color,
    /// Resolved button style captured while the child was painted.
    pub(crate) style: button::Style,
}

/// Callback consuming a button observation valid only during the call.
type Report = fn(ButtonDraw<'_>);

thread_local! {
    //// Thread-local observer installed while constructing decorated content.
    static INSPECT: Cell<Option<Report>> = const { Cell::new(None) };
    //// Scoped capture of a resolved button style during an observed draw.
    static BUTTON: Cell<Option<Option<button::Style>>> = const { Cell::new(None) };
}

/// Collect button draw observations for content built inside the supplied closure.
pub(crate) fn inspect<T>(report: Report, build: impl FnOnce() -> T) -> T {
    local::scoped(&INSPECT, Some(report), build)
}

/// Remember the resolved button style only during an observed paint pass.
pub(crate) fn observe_button(style: button::Style) {
    if BUTTON.get().is_some() {
        BUTTON.set(Some(Some(style)));
    }
}

/// Collects the identity and text needed to describe an observed button.
struct Inspection {
    /// Callback retained for subsequent button draws.
    report: Report,
    /// First available container ID found during traversal.
    id: String,
    /// Accumulated descendant text in traversal order.
    label: String,
}

impl widget::Operation for Inspection {
    /// Visit nested widgets to gather inspection data.
    fn traverse(&mut self, visit: &mut dyn FnMut(&mut dyn widget::Operation)) {
        visit(self);
    }

    /// Record the first available container identifier.
    fn container(&mut self, id: Option<&widget::Id>, _: Rectangle) {
        if self.id.is_empty()
            && let Some(id) = id
        {
            self.id = id.to_string();
        }
    }

    /// Append a text fragment to the observed label.
    fn text(&mut self, _: Option<&widget::Id>, _: Rectangle, text: &str) {
        self.label.push_str(text);
    }
}

#[cfg(test)]
mod tests;
